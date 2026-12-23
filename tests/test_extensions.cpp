#include "adblock.h"
#include "app_context.h"
#include "browser_window.h"
#include "extensions.h"
#include "flash.h"
#include "ai_chat.h"
#include "kite_pages.h"
#include "kite_urls.h"
#include "privacy.h"
#include "profile.h"
#include "settings.h"
#include "url_utils.h"

#include <cstdint>
#include <filesystem>
#include <fstream>
#include <functional>
#include <gdk/gdkkeysyms.h>
#include <jsc/jsc.h>
#include <libsoup/soup.h>
#include <string>
#include <vector>

namespace {

bool wait_for(const std::function<bool()> &condition) {
    gint64 until = g_get_monotonic_time() + 15 * G_USEC_PER_SEC;
    while (!condition() && g_get_monotonic_time() < until) {
        g_main_context_iteration(nullptr, FALSE);
        g_usleep(1000);
    }
    return condition();
}

void write_file(const std::string &path, const char *contents) {
    g_assert_true(g_file_set_contents(path.c_str(), contents, -1, nullptr));
}

void serve_page(SoupServer *, SoupServerMessage *message, const char *path, GHashTable *, gpointer) {
    std::string page;
    const char *mime = "text/html";
    if (g_str_equal(path, "/v1/models")) {
        mime = "application/json";
        page = R"({"data":[{"id":"kite-test-model"}]})";
    } else if (g_str_equal(path, "/v1/chat/completions")) {
        mime = "text/event-stream";
        page = "data: {\"choices\":[{\"delta\":{\"content\":\"Kite test reply\"}}]}\n\ndata: [DONE]\n\n";
    } else if (g_str_equal(path, "/child")) {
        page = R"HTML(<body onload="parent.postMessage({topOnly:!!document.documentElement.dataset.top,
                    allFrames:document.documentElement.dataset.allFrames}, '*')">child</body>)HTML";
    } else if (g_str_equal(path, "/blocked.js")) {
        mime = "application/javascript";
        page = "window.__dnrBlockedLoaded = true;";
    } else if (g_str_equal(path, "/allowed.js")) {
        mime = "application/javascript";
        page = "window.__dnrAllowedLoaded = true;";
    } else if (g_str_equal(path, "/site-seed")) {
        soup_message_headers_append(soup_server_message_get_response_headers(message), "Set-Cookie",
                                    "kite_seed=1; Path=/; Max-Age=3600");
        page = R"HTML(<!DOCTYPE html><html><head><title>SEEDING</title></head><body><script>
            document.cookie = 'kite_client=1; path=/; max-age=3600';
            localStorage.setItem('kite_test_key', 'kite_test_val');
            document.title = 'SEED_DONE';
        </script></body></html>)HTML";
    } else if (g_str_equal(path, "/dnr-test")) {
        page = R"HTML(<html><head>
            <script src="/blocked.js"></script>
            <script src="/allowed.js"></script>
        </head><body><script>
            addEventListener('load', () => {
                document.title = (!window.__dnrBlockedLoaded && window.__dnrAllowedLoaded) ? 'DNR_PASS' : 'DNR_FAIL';
            });
        </script></body></html>)HTML";
    } else {
        int port = g_uri_get_port(soup_server_message_get_uri(message));
        page = R"(<body><script>window.addEventListener('message', e => {
            if (e.origin !== location.origin)
                document.documentElement.dataset.crossFrame =
                    e.data.allFrames === 'yes' && !e.data.topOnly ? 'pass' : 'fail';
        });</script><iframe src='/child'></iframe><iframe src='http://localhost:)" +
            std::to_string(port) + "/child'></iframe></body>";
    }
    soup_server_message_set_status(message, SOUP_STATUS_OK, nullptr);
    soup_server_message_set_response(message, mime, SOUP_MEMORY_COPY, page.data(), page.size());
}

uint32_t zip_crc32(const std::string &data) {
    uint32_t crc = 0xffffffffu;
    for (unsigned char b : data) {
        crc ^= b;
        for (int i = 0; i < 8; i++)
            crc = (crc >> 1) ^ (0xedb88320u & (0u - (crc & 1u)));
    }
    return ~crc;
}

void write_zip_u16(std::string &buf, uint16_t v) {
    buf.push_back(static_cast<char>(v & 0xff));
    buf.push_back(static_cast<char>((v >> 8) & 0xff));
}

void write_zip_u32(std::string &buf, uint32_t v) {
    buf.push_back(static_cast<char>(v & 0xff));
    buf.push_back(static_cast<char>((v >> 8) & 0xff));
    buf.push_back(static_cast<char>((v >> 16) & 0xff));
    buf.push_back(static_cast<char>((v >> 24) & 0xff));
}

void create_ext_zip(const std::string &zip_path, const std::vector<std::pair<std::string, std::string>> &files) {
    std::string out;
    std::string central;
    for (const auto &[name, data] : files) {
        uint32_t offset = static_cast<uint32_t>(out.size());
        uint32_t crc = zip_crc32(data);
        uint32_t size = static_cast<uint32_t>(data.size());
        uint16_t nlen = static_cast<uint16_t>(name.size());
        write_zip_u32(out, 0x04034b50u);
        write_zip_u16(out, 20);
        write_zip_u16(out, 0);
        write_zip_u16(out, 0);
        write_zip_u16(out, 0);
        write_zip_u16(out, 0);
        write_zip_u32(out, crc);
        write_zip_u32(out, size);
        write_zip_u32(out, size);
        write_zip_u16(out, nlen);
        write_zip_u16(out, 0);
        out += name + data;

        write_zip_u32(central, 0x02014b50u);
        write_zip_u16(central, (3u << 8) | 20u);
        write_zip_u16(central, 20);
        write_zip_u16(central, 0);
        write_zip_u16(central, 0);
        write_zip_u16(central, 0);
        write_zip_u16(central, 0);
        write_zip_u32(central, crc);
        write_zip_u32(central, size);
        write_zip_u32(central, size);
        write_zip_u16(central, nlen);
        write_zip_u16(central, 0);
        write_zip_u16(central, 0);
        write_zip_u16(central, 0);
        write_zip_u16(central, 0);
        write_zip_u32(central, 0100644u << 16);
        write_zip_u32(central, offset);
        central += name;
    }
    uint32_t cd_offset = static_cast<uint32_t>(out.size());
    uint32_t cd_size = static_cast<uint32_t>(central.size());
    out += central;
    write_zip_u32(out, 0x06054b50u);
    write_zip_u16(out, 0);
    write_zip_u16(out, 0);
    write_zip_u16(out, static_cast<uint16_t>(files.size()));
    write_zip_u16(out, static_cast<uint16_t>(files.size()));
    write_zip_u32(out, cd_size);
    write_zip_u32(out, cd_offset);
    write_zip_u16(out, 0);
    std::ofstream f(zip_path, std::ios::binary);
    f.write(out.data(), static_cast<std::streamsize>(out.size()));
    g_assert_true(f.good());
}

GtkDialog *question_dialog() {
    GList *windows = gtk_window_list_toplevels();
    GtkDialog *dialog = nullptr;
    for (GList *item = windows; item; item = item->next) {
        if (GTK_IS_MESSAGE_DIALOG(item->data) && gtk_widget_get_visible(GTK_WIDGET(item->data))) {
            dialog = GTK_DIALOG(item->data);
            break;
        }
    }
    g_list_free(windows);
    return dialog;
}

gboolean intercept_retry(WebKitWebView *, WebKitPolicyDecision *decision, WebKitPolicyDecisionType kind,
                         gpointer data) {
    if (kind != WEBKIT_POLICY_DECISION_TYPE_NAVIGATION_ACTION)
        return FALSE;
    auto *action = webkit_navigation_policy_decision_get_navigation_action(WEBKIT_NAVIGATION_POLICY_DECISION(decision));
    const char *uri = webkit_uri_request_get_uri(webkit_navigation_action_get_request(action));
    if (!g_str_has_prefix(uri, "https://html.duckduckgo.com/"))
        return FALSE;
    *static_cast<std::string *>(data) = uri;
    webkit_policy_decision_ignore(decision);
    return TRUE;
}

struct JsEvalState {
    bool done = false;
    std::string value;
};

std::string eval_js_string(WebKitWebView *web_view, const char *script) {
    JsEvalState state;
    webkit_web_view_evaluate_javascript(
        web_view, script, -1, nullptr, nullptr, nullptr,
        [](GObject *source, GAsyncResult *res, gpointer user_data) {
            auto *st = static_cast<JsEvalState *>(user_data);
            GError *err = nullptr;
            g_autoptr(JSCValue) val =
                webkit_web_view_evaluate_javascript_finish(WEBKIT_WEB_VIEW(source), res, &err);
            if (err) {
                g_error_free(err);
            } else if (val && jsc_value_is_string(val)) {
                g_autofree gchar *str = jsc_value_to_string(val);
                if (str)
                    st->value = str;
            }
            st->done = true;
        },
        &state);
    g_assert_true(wait_for([&] { return state.done; }));
    return state.value;
}

} // namespace

int main(int argc, char **argv) {
    if (!gtk_init_check(&argc, &argv))
        return 77;

    g_autofree gchar *tmp = g_dir_make_tmp("kite-extension-test-XXXXXX", nullptr);
    g_assert_nonnull(tmp);
    for (const char *key : {"XDG_DATA_HOME", "XDG_CONFIG_HOME", "XDG_CACHE_HOME"})
        g_setenv(key, tmp, TRUE);
    // GTK may already have cached XDG paths. Guest data is always isolated.
    g_assert_true(profile_init_guest());
    load_settings();
    init_adblocker();
    flash_init_embeds();
    ai_chat_init();
    app_context_init();
    init_kite_pages(app_webkit_context());
    std::string dir = std::string(extensions_directory()) + "/fixture";
    g_assert_cmpint(g_mkdir_with_parents(dir.c_str(), 0700), ==, 0);
    write_file(dir + "/manifest.json", R"({
        "name":"Fixture","version":"1","manifest_version":2,"permissions":["storage"],
        "content_scripts":[{"matches":["<all_urls>"],"js":["top.js"]}]
    })");
    std::string all_frames_dir = std::string(extensions_directory()) + "/all-frames";
    g_assert_cmpint(g_mkdir_with_parents(all_frames_dir.c_str(), 0700), ==, 0);
    write_file(all_frames_dir + "/manifest.json", R"({
        "name":"All Frames","version":"1","manifest_version":2,
        "content_scripts":[{"matches":["<all_urls>"],"js":["frames.js"],"all_frames":true}]
    })");
    write_file(all_frames_dir + "/frames.js", "document.documentElement.dataset.allFrames = 'yes';");
    write_file(dir + "/top.js", R"JS(
        document.documentElement.dataset.top = 'yes';
        if (window === top) addEventListener('load', async () => {
            try {
                const child = frames[0].document.documentElement.dataset;
                if (child.top || child.allFrames !== 'yes') throw Error('incorrect frame scope');
                if (frames[0].__kiteExtensionShim) throw Error('top-only shim present in child frame');
                const local = chrome.storage.local;
                const quota = chrome.storage.QUOTA_BYTES;
                if (quota !== 5242880) throw Error('incorrect advertised quota');
                await local.set({v: 'x'.repeat(quota - '{"v":""}'.length)});
                let error;
                try { await chrome.storage.sync.set({extra: 'x'.repeat(6 * 1024 * 1024)}); }
                catch (e) { error = e.message; }
                if (error !== 'Extension storage quota exceeded (5 MB)') throw Error('quota error: ' + error);
                const stored = await local.get(null);
                if (stored.extra || JSON.stringify(stored).length !== quota) throw Error('failed write changed data');
                await local.clear();
                await local.set({small: 1});
                if ((await local.get('small')).small !== 1) throw Error('clear did not release quota');
                if (document.documentElement.dataset.crossFrame !== 'pass') throw Error('cross-origin frame scope');
                document.title = 'PASS';
            } catch (e) { document.title = 'FAIL ' + e; }
        });
    )JS");
    extensions_init(app_webkit_context());

    g_autoptr(SoupServer) server = soup_server_new(nullptr, nullptr);
    soup_server_add_handler(server, nullptr, serve_page, nullptr, nullptr);
    g_assert_true(soup_server_listen_local(server, 0, SOUP_SERVER_LISTEN_IPV4_ONLY, nullptr));
    GSList *uris = soup_server_get_uris(server);
    g_autofree gchar *url = g_uri_to_string(static_cast<GUri *>(uris->data));
    g_slist_free_full(uris, reinterpret_cast<GDestroyNotify>(g_uri_unref));
    create_browser_window(url);
    auto *view = get_active_webview();
    g_assert_true(wait_for([&] {
        const char *title = webkit_web_view_get_title(view);
        return title && (g_str_equal(title, "PASS") || g_str_has_prefix(title, "FAIL"));
    }));
    g_assert_cmpstr(webkit_web_view_get_title(view), ==, "PASS");
    g_assert_true(extensions_change_access("fixture", "<all_urls>"));
    for (auto &ext : extensions_list()) {
        g_assert_false(ext.incognito);
        if (ext.id == "fixture") g_assert_cmpuint(ext.withheld.size(), ==, 1);
    }
    g_assert_true(extensions_change_access("fixture", ""));
    for (auto &ext : extensions_list())
        if (ext.id == "fixture") g_assert_true(ext.incognito);
    g_assert_true(extensions_remove("fixture"));
    g_assert_true(extensions_remove("all-frames"));

    // Test zip install, DNR runtime + WebKit filter compilation, options page,
    // toolbar popover/popup, and keyboard commands.
    std::string zip_path = std::string(tmp) + "/dnr-suite.zip";
    create_ext_zip(zip_path, {
        {"dnr-suite/manifest.json", R"JSON({
            "manifest_version": 3,
            "name": "DNR Suite",
            "version": "1.2",
            "permissions": ["storage", "alarms", "tabs", "scripting", "declarativeNetRequest"],
            "host_permissions": ["http://127.0.0.1/*"],
            "options_ui": { "page": "options.html" },
            "action": { "default_popup": "popup.html", "default_title": "DNR Popup", "default_icon": "icon.svg" },
            "background": { "service_worker": "bg.js" },
            "declarative_net_request": {
                "rule_resources": [
                    { "id": "static_rules", "enabled": true, "path": "rules.json" }
                ]
            },
            "commands": {
                "ping-command": {
                    "suggested_key": { "linux": "Ctrl+Shift+Y", "default": "Ctrl+Shift+Y" },
                    "description": "Ping background"
                },
                "_execute_action": {
                    "suggested_key": { "default": "Alt+Shift+P" }
                }
            }
        })JSON"},
        {"dnr-suite/rules.json", R"JSON([
            {
                "id": 1,
                "priority": 1,
                "action": { "type": "block" },
                "condition": { "urlFilter": "||127.0.0.1^*/blocked.js", "resourceTypes": ["script"] }
            },
            {
                "id": 2,
                "priority": 1,
                "action": { "type": "block" },
                "condition": { "urlFilter": "||127.0.0.1^*/allowed.js", "resourceTypes": ["script"] }
            },
            {
                "id": 3,
                "priority": 1,
                "action": { "type": "allow" },
                "condition": { "urlFilter": "||127.0.0.1^*/allowed.js", "resourceTypes": ["script"] }
            }
        ])JSON"},
        {"dnr-suite/bg.js", R"JS(
            chrome.alarms.onAlarm.addListener(alarm => {
                if (typeof document === "undefined") chrome.storage.session.set({fired: alarm.name});
            });
            chrome.commands.onCommand.addListener((cmd) => {
                chrome.storage.local.set({ lastCommand: cmd });
            });
        )JS"},
        {"dnr-suite/options.html", "<!DOCTYPE html><html><head><title>Opts</title></head><body><script src='options.js'></script></body></html>"},
        {"dnr-suite/options.js", R"JS(
            (async () => {
                try {
                    if (!chrome.runtime || !chrome.declarativeNetRequest || !chrome.commands || !chrome.action)
                        throw Error('missing chrome APIs');
                    if ((await chrome.management.getSelf()).id !== "dnr-suite") throw Error("management");
                    const target = (await chrome.tabs.query({})).find(tab => tab.url.endsWith("/dnr-test"));
                    const results = await chrome.scripting.executeScript({
                        target:{tabId:target.id}, func: n => n+1, args:[41]
                    });
                    if (results[0].result !== 42) throw Error("scripting");
                    await chrome.alarms.create("wake", {when:Date.now()+50});
                    for (let i=0; i<100 && !(await chrome.storage.session.get("fired")).fired; ++i)
                        await new Promise(resolve => setTimeout(resolve, 20));
                    if ((await chrome.storage.session.get("fired")).fired !== "wake") throw Error("worker alarm");
                    if ((await chrome.storage.local.get("fired")).fired) throw Error("storage isolation");
                    const cmds = await chrome.commands.getAll();
                    if (!cmds || cmds.length !== 2) throw Error('bad commands count');
                    const rs = await chrome.declarativeNetRequest.getEnabledRulesets();
                    if (rs.length !== 1 || rs[0] !== 'static_rules') throw Error('bad rulesets');
                    await chrome.declarativeNetRequest.updateDynamicRules({
                        addRules: [{
                            id: 101,
                            priority: 2,
                            action: { type: 'block' },
                            condition: { urlFilter: '||dyn.example^', resourceTypes: ['script'] }
                        }]
                    });
                    const dyn = await chrome.declarativeNetRequest.getDynamicRules();
                    if (!dyn || dyn.length !== 1 || dyn[0].id !== 101) throw Error('bad dynamic rules');
                    await chrome.action.setBadgeText({ text: 'ON' });
                    await chrome.storage.local.set({ optionsRan: true });
                    document.title = 'OPTIONS_PASS';
                } catch (e) {
                    document.title = 'OPTIONS_FAIL ' + e;
                }
            })();
        )JS"},
        {"dnr-suite/popup.html", "<!DOCTYPE html><html><body><p id='p'>Popup</p><script>chrome.storage.local.set({popupOpened:true});</script></body></html>"},
        {"dnr-suite/icon.svg", "<svg xmlns='http://www.w3.org/2000/svg' width='16' height='16'></svg>"}
    });

    std::string zip_err;
    g_assert_true(extensions_install_from_zip(zip_path.c_str(), &zip_err));

    bool found_suite = false;
    for (const auto &ext : extensions_list()) {
        if (ext.id == "dnr-suite") {
            found_suite = true;
            g_assert_true(ext.enabled);
            g_assert_true(ext.has_options());
            g_assert_true(ext.has_popup());
            g_assert_cmpstr(ext.popup_title.c_str(), ==, "DNR Popup");
            g_assert_cmpstr(ext.icon_path.c_str(), ==, "icon.svg");
            g_assert_cmpint(ext.dnr_rule_count, ==, 3);
            g_assert_cmpuint(ext.commands.size(), ==, 2);
        }
    }
    g_assert_true(found_suite);

    // Wait briefly for WebKitUserContentFilterStore async compilation, then load /dnr-test
    gint64 settle_until = g_get_monotonic_time() + 500000;
    while (g_get_monotonic_time() < settle_until) {
        g_main_context_iteration(nullptr, FALSE);
        g_usleep(5000);
    }

    std::string dnr_url = std::string(url) + "dnr-test";
    webkit_web_view_load_uri(view, dnr_url.c_str());
    g_assert_true(wait_for([&] {
        const char *title = webkit_web_view_get_title(view);
        return title && (g_str_equal(title, "DNR_PASS") || g_str_equal(title, "DNR_FAIL"));
    }));
    g_assert_cmpstr(webkit_web_view_get_title(view), ==, "DNR_PASS");

    // Open options page and verify chrome.* bridge works on kite-ext:// tab
    g_assert_true(extensions_open_options("dnr-suite"));
    auto *opt_view = get_active_webview();
    g_assert_true(wait_for([&] {
        const char *title = webkit_web_view_get_title(opt_view);
        return title && (g_str_equal(title, "OPTIONS_PASS") || g_str_has_prefix(title, "OPTIONS_FAIL"));
    }));
    g_assert_cmpstr(webkit_web_view_get_title(opt_view), ==, "OPTIONS_PASS");

    // Trigger keyboard command and verify background received it
    g_assert_true(extensions_handle_key_press(
        GDK_KEY_y, static_cast<GdkModifierType>(GDK_CONTROL_MASK | GDK_SHIFT_MASK), browser().btn_extensions));
    g_assert_true(wait_for([&] {
        std::string storage_path = std::string(profile_extension_storage_dir()) + "/dnr-suite.json";
        g_autofree gchar *contents = nullptr;
        return g_file_get_contents(storage_path.c_str(), &contents, nullptr, nullptr) &&
               std::string(contents).find("ping-command") != std::string::npos;
    }));

    // Exercise toolbar popover and popup window creation
    extensions_show_toolbar_popover(browser().btn_extensions);
    g_assert_true(extensions_handle_key_press(
        GDK_KEY_p, static_cast<GdkModifierType>(GDK_MOD1_MASK | GDK_SHIFT_MASK), browser().btn_extensions));
    g_assert_true(wait_for([&] {
        std::string storage_path = std::string(profile_extension_storage_dir()) + "/dnr-suite.json";
        g_autofree gchar *contents = nullptr;
        return g_file_get_contents(storage_path.c_str(), &contents, nullptr, nullptr) &&
               std::string(contents).find("popupOpened") != std::string::npos;
    }));
    g_assert_true(extensions_remove("dnr-suite"));

    // Restore original active view for subsequent tests
    view = get_active_webview();

    // Supply a local document with a Google challenge URL and intercept outgoing retries.
    std::string retry;
    g_signal_connect(view, "decide-policy", G_CALLBACK(intercept_retry), &retry);
    for (int response : {GTK_RESPONSE_CANCEL, GTK_RESPONSE_APPLY, GTK_RESPONSE_YES}) {
        std::string challenge = "https://www.google.com/sorry/index?continue=https%3A%2F%2Fwww.google.com"
                                "%2Fsearch%3Fq%3Dtest" + std::to_string(-response);
        webkit_web_view_load_html(view, "<title>Challenge</title>", challenge.c_str());
        g_assert_true(wait_for([] { return question_dialog() != nullptr; }));
        g_assert_true(retry.empty());
        gtk_dialog_response(question_dialog(), response);
        if (response != GTK_RESPONSE_CANCEL) {
            g_assert_true(wait_for([&] { return !retry.empty(); }));
            std::string expected = "https://html.duckduckgo.com/html/?q=test" + std::to_string(-response);
            g_assert_cmpstr(retry.c_str(), ==, expected.c_str());
            retry.clear();
        } else {
            g_assert_cmpstr(webkit_web_view_get_uri(view), ==, challenge.c_str());
        }
        load_settings();
        g_assert_cmpint(settings_google_fallback(), ==, response == GTK_RESPONSE_YES);
    }

    // Smoke test kite://sites dashboard: seed cookies/localStorage, permissions, zoom, and content exceptions.
    std::string seed_url = std::string(url) + "site-seed";
    webkit_web_view_load_uri(view, seed_url.c_str());
    g_assert_true(wait_for([&] {
        const char *title = webkit_web_view_get_title(view);
        return title && g_str_equal(title, "SEED_DONE") && !webkit_web_view_is_loading(view);
    }));

    std::string seed_origin = url_origin(seed_url, true);
    std::string seed_host = url_host(seed_url);
    remember_permission_decision("notifications", seed_origin.c_str(), TRUE);
    settings_set_site_zoom(seed_origin.c_str(), 1.25);
    set_site_content("disable_javascript", seed_host, false);
    settings_set_site_adblock_enabled(seed_host.c_str(), false);
    save_settings();

    g_assert_true(wait_for([&] {
        for (const auto &entry : site_data_collect()) {
            if (entry.host == seed_host &&
                (!entry.data_types.empty() || entry.cookie_count > 0 || entry.has_webkit_cookies))
                return true;
        }
        return false;
    }));

    webkit_web_view_load_uri(view, KITE_SITES_URL);
    g_assert_true(wait_for([&] {
        const char *cur = webkit_web_view_get_uri(view);
        return cur && g_str_has_prefix(cur, KITE_SITES_URL) && !webkit_web_view_is_loading(view);
    }));

    std::string dom_check = eval_js_string(view, R"JS((() => {
        const card = document.querySelector('.site-card[data-host="127.0.0.1"]');
        if (!card) return 'NO_CARD';
        const text = card.innerText || card.textContent || '';
        const checks = ['127.0.0.1', 'notifications', '125%', 'Adblock off', 'JavaScript off'];
        for (const c of checks) {
            if (!text.includes(c)) return 'MISSING:' + c + ' IN:' + text;
        }
        if (!text.includes('Cookies') && !text.includes('Local Storage') && !text.includes('cookie'))
            return 'MISSING_STORAGE IN:' + text;
        return 'DOM_OK';
    })())JS");
    g_assert_cmpstr(dom_check.c_str(), ==, "DOM_OK");

    std::string click_res = eval_js_string(view, R"JS((() => {
        const btn = document.querySelector('.site-card[data-host="127.0.0.1"] button.clear-site-btn');
        if (!btn) return 'NO_BTN';
        btn.click();
        return 'CLICKED';
    })())JS");
    g_assert_cmpstr(click_res.c_str(), ==, "CLICKED");
    g_assert_true(wait_for([&] {
        const char *cur = webkit_web_view_get_uri(view);
        return cur && g_str_has_prefix(cur, "kite://sites/clear") && !webkit_web_view_is_loading(view);
    }));

    std::string cleared_dom = eval_js_string(view, R"JS((() => {
        const card = document.querySelector('.site-card[data-host="127.0.0.1"]');
        if (card) return 'CARD_STILL_PRESENT';
        const notice = document.querySelector('.notice');
        if (!notice || !notice.textContent.includes('127.0.0.1')) return 'NO_NOTICE';
        return 'CLEARED_OK';
    })())JS");
    g_assert_cmpstr(cleared_dom.c_str(), ==, "CLEARED_OK");
    g_assert_cmpint(get_permission_decision("notifications", seed_origin.c_str()), ==, -1);
    g_assert_cmpfloat(settings_site_zoom(seed_origin.c_str()), ==, 1.0);
    g_assert_true(settings_site_adblock_enabled(seed_host.c_str()));
    g_assert_true(site_content_enabled("disable_javascript", seed_host));

    // Exercise the global clear form with a bounded time range as well.
    std::string global_click = eval_js_string(view, R"JS((() => {
        const form = document.getElementById('site-clear-form');
        const range = document.getElementById('clear-range');
        const btn = document.getElementById('clear-selected-btn');
        if (!form || !range || !btn) return 'NO_FORM';
        range.value = 'hour';
        btn.click();
        return 'GLOBAL_CLICKED';
    })())JS");
    g_assert_cmpstr(global_click.c_str(), ==, "GLOBAL_CLICKED");
    g_assert_true(wait_for([&] {
        const char *cur = webkit_web_view_get_uri(view);
        return cur && g_str_has_prefix(cur, "kite://sites/clear") &&
               std::string(cur).find("range=hour") != std::string::npos &&
               !webkit_web_view_is_loading(view);
    }));

    auto open_internal = [&](const char *uri) {
        webkit_web_view_load_uri(view, uri);
        g_assert_true(wait_for([&] {
            return !webkit_web_view_is_loading(view) && g_strcmp0(webkit_web_view_get_uri(view), uri) == 0;
        }));
    };
    open_internal("kite://diagnostics");
    g_assert_true(eval_js_string(view, "document.body.innerText").find("WebKitGTK") != std::string::npos);
    for (GtkWidget *widget : {browser().btn_back, browser().btn_forward, browser().btn_reload,
                              browser().btn_ai, browser().btn_tools, browser().url_entry}) {
        auto *name = atk_object_get_name(gtk_widget_get_accessible(widget));
        g_assert_true(name && *name);
        g_assert_true(gtk_widget_get_can_focus(widget));
    }
    gtk_widget_grab_focus(browser().url_entry);
    GdkEventKey key{};
    key.type = GDK_KEY_PRESS;
    key.keyval = GDK_KEY_F6;
    gboolean handled = FALSE;
    g_signal_emit_by_name(browser().main_window, "key-press-event", &key, &handled);
    g_assert_true(handled && gtk_widget_is_focus(GTK_WIDGET(view)));
    key.state = GDK_SHIFT_MASK;
    g_signal_emit_by_name(browser().main_window, "key-press-event", &key, &handled);
    g_assert_true(handled && gtk_widget_is_focus(browser().url_entry));

    settings_set_ai_provider("ollama");
    settings_set_ai_endpoint((std::string(url) + "v1/chat/completions").c_str());
    settings_set_ai_model("kite-test-model");
    open_internal("kite://ai");
    eval_js_string(view, R"JS((() => {
        document.querySelector('#discover').click();
        const timer = setInterval(() => {
            if (document.querySelector('#model-choice').options[1]?.value === 'kite-test-model') {
                clearInterval(timer);
                document.title = 'MODELS_OK';
            }
        }, 100);
        return 'started';
    })())JS");
    bool discovered = wait_for([&] { return g_strcmp0(webkit_web_view_get_title(view), "MODELS_OK") == 0; });
    if (!discovered) g_test_message("%s", eval_js_string(view, "document.querySelector('#ai-status').textContent").c_str());
    g_assert_true(discovered);
    auto preview = eval_js_string(view, R"JS((() => {
        window.__kiteAiOnEvent({type:'page_context', title:'Demo', text:'Private text', autoSummarize:true});
        const dialog = document.querySelector('#context-preview');
        if (!dialog.open || !dialog.innerText.includes('Private text')) return 'MISSING';
        if (document.activeElement.id !== 'preview-cancel') return 'FOCUS';
        document.activeElement.click();
        return !dialog.open && !document.querySelector('.ai-msg.user') ? 'OK' : 'SENT';
    })())JS");
    g_assert_cmpstr(preview.c_str(), ==, "OK");
    eval_js_string(view, R"JS((() => {
        document.querySelector('#ai-context-clear').click();
        document.querySelector('#ai-input').value = 'Test prompt';
        document.querySelector('#ai-send').click();
        const timer = setInterval(() => {
            if (document.querySelector('#ai-messages').innerText.includes('Kite test reply')) {
                clearInterval(timer);
                document.title = 'STREAM_OK';
            }
        }, 100);
        return 'started';
    })())JS");
    g_assert_true(wait_for([&] { return g_strcmp0(webkit_web_view_get_title(view), "STREAM_OK") == 0; }));
    open_internal("kite://flash");
    eval_js_string(view, R"JS((() => {
        const files = new DataTransfer();
        files.items.add(new File([new Uint8Array([70,87,83,7,29,0,0,0,112,0,12,128,0,0,150,0,0,24,1,0,67,2,18,119,170,64,0,0,0])], 'test.swf'));
        const input = document.getElementById('file');
        input.files = files.files;
        input.dispatchEvent(new Event('change'));
        const timer = setInterval(() => {
            if (document.querySelector('ruffle-player')?.ruffle?.()?.metadata?.width === 320) {
                clearInterval(timer);
                document.title = 'SWF_OK';
            }
        }, 100);
        return 'started';
    })())JS");
    bool played = wait_for([&] { return g_strcmp0(webkit_web_view_get_title(view), "SWF_OK") == 0; });
    if (!played) g_test_message("%s", eval_js_string(view, "document.body.innerText").c_str());
    g_assert_true(played);

    webkit_web_view_load_uri(view, dnr_url.c_str());
    g_assert_true(wait_for([&] { return g_strcmp0(webkit_web_view_get_title(view), "DNR_FAIL") == 0; }));
    bool prompted = false;
    auto source = g_timeout_add(50, [](gpointer data) -> gboolean {
        GList *windows = gtk_window_list_toplevels();
        for (auto *node = windows; node; node = node->next) {
            if (!GTK_IS_MESSAGE_DIALOG(node->data) || !gtk_widget_get_visible(GTK_WIDGET(node->data))) continue;
            *static_cast<bool *>(data) = true;
            gtk_dialog_response(GTK_DIALOG(node->data), GTK_RESPONSE_ACCEPT);
        }
        g_list_free(windows);
        return G_SOURCE_CONTINUE;
    }, &prompted);
    eval_js_string(view, R"JS((() => {
        const embed = document.createElement('embed');
        embed.type = 'application/x-shockwave-flash';
        document.body.append(embed);
        setInterval(() => { if (window.RufflePlayer?.newest) document.title = 'EMBED_OK'; }, 100);
        return 'started';
    })())JS");
    g_assert_true(wait_for([&] { return g_strcmp0(webkit_web_view_get_title(view), "EMBED_OK") == 0; }));
    g_source_remove(source);
    g_assert_true(prompted);

    profile_cleanup_guest();
    std::filesystem::remove_all(tmp);
}
