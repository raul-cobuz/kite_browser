#include "ai_chat.h"

#include <glib.h>
#include <jsc/jsc.h>
#include <libsoup/soup.h>

#include <cstring>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "adblock.h"
#include "ai_logic.h"
#include "browser_window.h"
#include "history.h"
#include "kite_urls.h"
#include "settings.h"
#include "tabs.h"

namespace {

constexpr gsize kReadChunkSize = 4096;
constexpr size_t kMaxRawBodyBytes = 256 * 1024;
constexpr size_t kMaxSelectionChars = 4000;
constexpr gint64 kWarmupCooldownUs = 4LL * 60 * G_USEC_PER_SEC;

struct ActiveRequest;

struct RegisteredView {
    WebKitWebView *view = nullptr;
    std::string token;
    ActiveRequest *active_request = nullptr;
};

struct ActiveRequest {
    std::string token;
    std::string request_id;
    std::string provider;
    std::string endpoint;
    std::string model;
    std::string api_key;
    GCancellable *cancellable = nullptr;
    SoupMessage *message = nullptr;
    GInputStream *stream = nullptr;
    guint status_code = 0;
    int retry_after_seconds = 0;
    bool is_sse = false;
    bool emitted_any_delta = false;
    bool finished = false;
    std::string line_buffer;
    std::string raw_body;
    char read_buf[kReadChunkSize];
};

SoupSession *ai_soup_session = nullptr;
std::unordered_set<WebKitUserContentManager *> registered_managers;
std::unordered_map<std::string, RegisteredView *> views_by_token;
std::unordered_map<WebKitWebView *, std::string> token_by_view;
WebKitWebView *last_content_view = nullptr;
std::string last_warmup_key;
gint64 last_warmup_time_us = 0;

SoupSession *get_soup_session() {
    if (!ai_soup_session) {
        ai_soup_session = soup_session_new();
        soup_session_set_timeout(ai_soup_session, 120);
        soup_session_set_user_agent(ai_soup_session, "KiteBrowser/0.1");
    }
    return ai_soup_session;
}

void append_json_escaped(GString *out, const std::string &text) {
    g_string_append_c(out, '"');
    for (unsigned char c : text) {
        switch (c) {
        case '"':
            g_string_append(out, "\\\"");
            break;
        case '\\':
            g_string_append(out, "\\\\");
            break;
        case '\b':
            g_string_append(out, "\\b");
            break;
        case '\f':
            g_string_append(out, "\\f");
            break;
        case '\n':
            g_string_append(out, "\\n");
            break;
        case '\r':
            g_string_append(out, "\\r");
            break;
        case '\t':
            g_string_append(out, "\\t");
            break;
        default:
            if (c < 0x20)
                g_string_append_printf(out, "\\u%04x", c);
            else
                g_string_append_c(out, static_cast<gchar>(c));
            break;
        }
    }
    g_string_append_c(out, '"');
}

bool view_is_ai_page(WebKitWebView *view) {
    if (!view || !WEBKIT_IS_WEB_VIEW(view))
        return false;
    const gchar *uri = webkit_web_view_get_uri(view);
    if (!uri)
        uri = static_cast<const gchar *>(g_object_get_data(G_OBJECT(view), "kite_requested_url"));
    return uri && g_str_has_prefix(uri, KITE_AI_URL);
}

RegisteredView *lookup_view(const std::string &token) {
    auto it = views_by_token.find(token);
    if (it == views_by_token.end())
        return nullptr;
    RegisteredView *rec = it->second;
    if (!rec || !rec->view || !view_is_ai_page(rec->view))
        return nullptr;
    return rec;
}

void dispatch_event(WebKitWebView *view, const std::string &json_payload) {
    if (!view || !WEBKIT_IS_WEB_VIEW(view))
        return;
    std::string script = "if (window.__kiteAiOnEvent) window.__kiteAiOnEvent(" + json_payload + ");";
    webkit_web_view_evaluate_javascript(view, script.c_str(), static_cast<gssize>(script.size()), nullptr, nullptr,
                                        nullptr, nullptr, nullptr);
}

void emit_simple_event(const std::string &token, const char *type, const std::string &request_id,
                       const char *field_name = nullptr, const std::string &field_value = "") {
    RegisteredView *rec = lookup_view(token);
    if (!rec)
        return;
    GString *out = g_string_sized_new(128);
    g_string_append(out, "{\"type\":");
    append_json_escaped(out, type);
    if (!request_id.empty()) {
        g_string_append(out, ",\"requestId\":");
        append_json_escaped(out, request_id);
    }
    if (field_name) {
        g_string_append_c(out, ',');
        append_json_escaped(out, field_name);
        g_string_append_c(out, ':');
        append_json_escaped(out, field_value);
    }
    g_string_append_c(out, '}');
    std::string json(out->str, out->len);
    g_string_free(out, TRUE);
    dispatch_event(rec->view, json);
}

void emit_error_with_models(const std::string &token, const std::string &request_id, const std::string &message,
                            const std::vector<std::string> &models) {
    RegisteredView *rec = lookup_view(token);
    if (!rec)
        return;
    GString *out = g_string_sized_new(256);
    g_string_append(out, "{\"type\":\"error\",\"requestId\":");
    append_json_escaped(out, request_id);
    g_string_append(out, ",\"message\":");
    append_json_escaped(out, message);
    if (!models.empty()) {
        g_string_append(out, ",\"models\":[");
        size_t limit = request_id == "discover" ? models.size() : std::min<size_t>(models.size(), 6);
        for (size_t i = 0; i < limit; ++i) {
            if (i > 0)
                g_string_append_c(out, ',');
            append_json_escaped(out, models[i]);
        }
        g_string_append_c(out, ']');
    }
    g_string_append_c(out, '}');
    std::string json(out->str, out->len);
    g_string_free(out, TRUE);
    dispatch_event(rec->view, json);
}

struct ModelDiscoveryJob {
    std::string token;
    std::string request_id;
    std::string error_message;
    SoupMessage *message = nullptr;
};

void on_models_discovery_done(GObject *source, GAsyncResult *res, gpointer user_data) {
    ModelDiscoveryJob *job = static_cast<ModelDiscoveryJob *>(user_data);
    GError *error = nullptr;
    GBytes *bytes = soup_session_send_and_read_finish(SOUP_SESSION(source), res, &error);
    std::vector<std::string> models;
    if (bytes && job->message && soup_message_get_status(job->message) < 400) {
        gsize len = 0;
        const char *data = static_cast<const char *>(g_bytes_get_data(bytes, &len));
        if (data && len > 0)
            models = ai_parse_models_response(std::string(data, len));
    }
    if (bytes)
        g_bytes_unref(bytes);
    g_clear_error(&error);
    if (job->message)
        g_object_unref(job->message);

    emit_error_with_models(job->token, job->request_id, job->error_message, models);
    delete job;
}

void fetch_available_models_for_error(ActiveRequest *req, const std::string &formatted_error) {
    std::string models_url = ai_models_list_url(req->endpoint);
    if (models_url.empty()) {
        emit_simple_event(req->token, "error", req->request_id, "message", formatted_error);
        return;
    }
    SoupMessage *msg = soup_message_new("GET", models_url.c_str());
    if (!msg) {
        emit_simple_event(req->token, "error", req->request_id, "message", formatted_error);
        return;
    }
    if (!req->api_key.empty()) {
        std::string auth = "Bearer " + req->api_key;
        soup_message_headers_replace(soup_message_get_request_headers(msg), "Authorization", auth.c_str());
    }
    ModelDiscoveryJob *job = new ModelDiscoveryJob{req->token, req->request_id, formatted_error, msg};
    soup_session_send_and_read_async(get_soup_session(), msg, G_PRIORITY_DEFAULT, nullptr, on_models_discovery_done,
                                     job);
}

void cancel_view_request(RegisteredView *rec) {
    if (!rec || !rec->active_request)
        return;
    ActiveRequest *req = rec->active_request;
    rec->active_request = nullptr;
    req->finished = true;
    if (req->cancellable)
        g_cancellable_cancel(req->cancellable);
}

void free_request(ActiveRequest *req) {
    if (!req)
        return;
    auto it = views_by_token.find(req->token);
    if (it != views_by_token.end() && it->second && it->second->active_request == req)
        it->second->active_request = nullptr;
    if (req->stream)
        g_object_unref(req->stream);
    if (req->message)
        g_object_unref(req->message);
    if (req->cancellable)
        g_object_unref(req->cancellable);
    delete req;
}

void on_view_destroyed(gpointer data, GObject *where_the_object_was) {
    (void)data;
    WebKitWebView *view = reinterpret_cast<WebKitWebView *>(where_the_object_was);
    auto it = token_by_view.find(view);
    if (it != token_by_view.end()) {
        auto rec_it = views_by_token.find(it->second);
        if (rec_it != views_by_token.end()) {
            RegisteredView *rec = rec_it->second;
            cancel_view_request(rec);
            delete rec;
            views_by_token.erase(rec_it);
        }
        token_by_view.erase(it);
    }
}

void on_last_content_view_destroyed(gpointer data, GObject *where_the_object_was) {
    (void)data;
    if (reinterpret_cast<GObject *>(last_content_view) == where_the_object_was)
        last_content_view = nullptr;
}

bool is_extractable_page_view(WebKitWebView *view, WebKitWebView *requester) {
    if (!view || view == requester || !WEBKIT_IS_WEB_VIEW(view))
        return false;
    if (gtk_widget_get_toplevel(GTK_WIDGET(view)) != browser().main_window ||
        view == browser().ai_webview || tab_is_suspended(view))
        return false;
    const gchar *uri = webkit_web_view_get_uri(view);
    if (!uri || !*uri)
        return false;
    if (g_str_has_prefix(uri, "kite://") || g_str_has_prefix(uri, "about:"))
        return false;
    return true;
}

WebKitWebView *find_context_webview(WebKitWebView *requester) {
    WebKitWebView *active = get_active_webview();
    if (is_extractable_page_view(active, requester))
        return active;

    if (split_view_active()) {
        for (GtkWidget *nb : {browser().notebook, browser().split_notebook}) {
            if (!nb)
                continue;
            gint page = gtk_notebook_get_current_page(GTK_NOTEBOOK(nb));
            if (page >= 0) {
                GtkWidget *child = gtk_notebook_get_nth_page(GTK_NOTEBOOK(nb), page);
                if (child && WEBKIT_IS_WEB_VIEW(child) &&
                    is_extractable_page_view(WEBKIT_WEB_VIEW(child), requester)) {
                    return WEBKIT_WEB_VIEW(child);
                }
            }
        }
    }

    if (is_extractable_page_view(last_content_view, requester))
        return last_content_view;

    for (GtkWidget *nb : {browser().notebook, browser().split_notebook}) {
        if (!nb)
            continue;
        gint count = gtk_notebook_get_n_pages(GTK_NOTEBOOK(nb));
        for (gint i = 0; i < count; ++i) {
            GtkWidget *child = gtk_notebook_get_nth_page(GTK_NOTEBOOK(nb), i);
            if (child && WEBKIT_IS_WEB_VIEW(child) &&
                is_extractable_page_view(WEBKIT_WEB_VIEW(child), requester)) {
                return WEBKIT_WEB_VIEW(child);
            }
        }
    }
    return nullptr;
}

struct PageContextJob {
    std::string requester_token;
    bool auto_summarize = false;
};

std::string jsc_prop_string(JSCValue *obj, const char *prop) {
    if (!obj || !jsc_value_is_object(obj))
        return "";
    JSCValue *val = jsc_value_object_get_property(obj, prop);
    std::string out;
    if (val && jsc_value_is_string(val)) {
        gchar *text = jsc_value_to_string(val);
        if (text) {
            out = text;
            g_free(text);
        }
    }
    if (val)
        g_object_unref(val);
    return out;
}

void on_page_context_extracted(GObject *source, GAsyncResult *res, gpointer user_data) {
    PageContextJob *job = static_cast<PageContextJob *>(user_data);
    GError *error = nullptr;
    JSCValue *result = webkit_web_view_evaluate_javascript_finish(WEBKIT_WEB_VIEW(source), res, &error);

    RegisteredView *rec = lookup_view(job->requester_token);
    if (!rec) {
        if (result)
            g_object_unref(result);
        g_clear_error(&error);
        delete job;
        return;
    }

    if (error || !result || !jsc_value_is_string(result)) {
        std::string msg = error && error->message ? error->message : "Could not read text from the active page.";
        emit_simple_event(job->requester_token, "page_context_error", "", "message", msg);
        if (result)
            g_object_unref(result);
        g_clear_error(&error);
        delete job;
        return;
    }

    gchar *raw_json = jsc_value_to_string(result);
    g_object_unref(result);

    std::string title;
    std::string url;
    std::string text;
    std::string selection;

    if (raw_json) {
        JSCContext *ctx = jsc_context_new();
        JSCValue *parsed = jsc_value_new_from_json(ctx, raw_json);
        if (parsed && !jsc_context_get_exception(ctx) && jsc_value_is_object(parsed)) {
            title = jsc_prop_string(parsed, "title");
            url = jsc_prop_string(parsed, "url");
            text = jsc_prop_string(parsed, "text");
            selection = jsc_prop_string(parsed, "selection");
        }
        if (parsed)
            g_object_unref(parsed);
        g_object_unref(ctx);
        g_free(raw_json);
    }

    std::string truncated_text = ai_truncate_page_context(text, KITE_AI_MAX_PAGE_CONTEXT_CHARS);
    std::string truncated_selection = ai_truncate_page_context(selection, kMaxSelectionChars);

    if (truncated_text.empty() && truncated_selection.empty()) {
        emit_simple_event(job->requester_token, "page_context_error", "", "message",
                          "The active page has no readable text content.");
        delete job;
        return;
    }

    GString *out = g_string_sized_new(512);
    g_string_append(out, "{\"type\":\"page_context\",\"title\":");
    append_json_escaped(out, title.empty() ? url : title);
    g_string_append(out, ",\"url\":");
    append_json_escaped(out, url);
    g_string_append(out, ",\"text\":");
    append_json_escaped(out, truncated_text);
    g_string_append(out, ",\"selection\":");
    append_json_escaped(out, truncated_selection);
    g_string_append(out, ",\"autoSummarize\":");
    g_string_append(out, job->auto_summarize ? "true" : "false");
    g_string_append_c(out, '}');
    std::string payload(out->str, out->len);
    g_string_free(out, TRUE);

    dispatch_event(rec->view, payload);
    delete job;
}

void start_page_context_extraction(const std::string &requester_token, bool auto_summarize) {
    RegisteredView *rec = lookup_view(requester_token);
    if (!rec)
        return;

    WebKitWebView *target = find_context_webview(rec->view);
    if (!target) {
        emit_simple_event(requester_token, "page_context_error", "", "message",
                          "Open a web page in a tab first to summarize or ask questions about it.");
        return;
    }

    static const char *kExtractJs = R"JS(
(function () {
  var title = document.title || '';
  var url = location.href || '';
  var selection = '';
  try {
    selection = window.getSelection ? String(window.getSelection()) : '';
  } catch (e) {}
  var text = document.body ? (document.body.innerText || '') : '';
  return JSON.stringify({ title: title, url: url, selection: selection, text: text });
})();
)JS";

    PageContextJob *job = new PageContextJob{requester_token, auto_summarize};
    webkit_web_view_evaluate_javascript(target, kExtractJs, -1, nullptr, nullptr, nullptr, on_page_context_extracted,
                                        job);
}

void process_sse_lines(ActiveRequest *req, bool flush_remaining) {
    std::string combined_delta;
    auto flush_delta = [&]() {
        if (!combined_delta.empty()) {
            req->emitted_any_delta = true;
            emit_simple_event(req->token, "delta", req->request_id, "text", combined_delta);
            combined_delta.clear();
        }
    };

    size_t pos = 0;
    while (!req->finished) {
        size_t nl = req->line_buffer.find('\n', pos);
        if (nl == std::string::npos)
            break;
        std::string line = req->line_buffer.substr(pos, nl - pos);
        pos = nl + 1;

        std::string delta;
        std::string err;
        bool done = false;
        if (ai_parse_sse_line(line, delta, err, done)) {
            if (!err.empty()) {
                flush_delta();
                req->finished = true;
                emit_simple_event(req->token, "error", req->request_id, "message",
                                  ai_format_error(req->provider, req->endpoint, req->model,
                                                  static_cast<int>(req->status_code), err));
                if (req->cancellable)
                    g_cancellable_cancel(req->cancellable);
                return;
            }
            if (!delta.empty())
                combined_delta += delta;
            if (done) {
                flush_delta();
                req->finished = true;
                emit_simple_event(req->token, "done", req->request_id);
                return;
            }
        }
    }
    if (pos > 0)
        req->line_buffer.erase(0, pos);

    if (flush_remaining && !req->finished && !req->line_buffer.empty()) {
        std::string delta;
        std::string err;
        bool done = false;
        if (ai_parse_sse_line(req->line_buffer, delta, err, done)) {
            if (!err.empty()) {
                flush_delta();
                req->finished = true;
                emit_simple_event(req->token, "error", req->request_id, "message",
                                  ai_format_error(req->provider, req->endpoint, req->model,
                                                  static_cast<int>(req->status_code), err));
                return;
            }
            if (!delta.empty())
                combined_delta += delta;
            if (done) {
                flush_delta();
                req->finished = true;
                emit_simple_event(req->token, "done", req->request_id);
                return;
            }
        }
        req->line_buffer.clear();
    }

    flush_delta();
}

void read_next_chunk(ActiveRequest *req);

void on_stream_read(GObject *source, GAsyncResult *res, gpointer user_data) {
    ActiveRequest *req = static_cast<ActiveRequest *>(user_data);
    GError *error = nullptr;
    gssize n = g_input_stream_read_finish(G_INPUT_STREAM(source), res, &error);

    if (g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED) || req->finished) {
        g_clear_error(&error);
        free_request(req);
        return;
    }

    if (n < 0) {
        std::string raw = error && error->message ? error->message : "Stream interrupted";
        g_clear_error(&error);
        req->finished = true;
        emit_simple_event(req->token, "error", req->request_id, "message",
                          ai_format_error(req->provider, req->endpoint, req->model, static_cast<int>(req->status_code),
                                          raw));
        free_request(req);
        return;
    }

    if (n > 0) {
        if (req->raw_body.size() < kMaxRawBodyBytes) {
            size_t room = kMaxRawBodyBytes - req->raw_body.size();
            req->raw_body.append(req->read_buf, std::min(static_cast<size_t>(n), room));
        }

        if (req->status_code >= 200 && req->status_code < 300) {
            if (!req->is_sse && req->raw_body.rfind("data:", 0) == 0)
                req->is_sse = true;
            if (req->is_sse) {
                req->line_buffer.append(req->read_buf, static_cast<size_t>(n));
                process_sse_lines(req, false);
                if (req->finished) {
                    free_request(req);
                    return;
                }
            }
        }
        read_next_chunk(req);
        return;
    }

    // EOF
    if (req->status_code >= 400) {
        std::string content;
        std::string parsed_err;
        ai_parse_json_response(req->raw_body, content, parsed_err);
        if (parsed_err.empty() && !req->raw_body.empty() && req->raw_body.size() < 400)
            parsed_err = req->raw_body;
        req->finished = true;
        std::string formatted = ai_format_error(req->provider, req->endpoint, req->model,
                                                static_cast<int>(req->status_code), parsed_err,
                                                req->retry_after_seconds);
        if (req->status_code == 404)
            fetch_available_models_for_error(req, formatted);
        else
            emit_simple_event(req->token, "error", req->request_id, "message", formatted);
        free_request(req);
        return;
    }

    if (req->is_sse) {
        process_sse_lines(req, true);
        if (!req->finished) {
            if (!req->emitted_any_delta) {
                std::string content;
                std::string parsed_err;
                if (ai_parse_json_response(req->raw_body, content, parsed_err)) {
                    emit_simple_event(req->token, "delta", req->request_id, "text", content);
                } else if (!parsed_err.empty()) {
                    emit_simple_event(req->token, "error", req->request_id, "message",
                                      ai_format_error(req->provider, req->endpoint, req->model,
                                                      static_cast<int>(req->status_code), parsed_err));
                    free_request(req);
                    return;
                }
            }
            req->finished = true;
            emit_simple_event(req->token, "done", req->request_id);
        }
        free_request(req);
        return;
    }

    // Non-streaming JSON response
    std::string content;
    std::string parsed_err;
    if (ai_parse_json_response(req->raw_body, content, parsed_err)) {
        emit_simple_event(req->token, "delta", req->request_id, "text", content);
        emit_simple_event(req->token, "done", req->request_id);
    } else {
        std::string err_msg = parsed_err.empty()
                                  ? "The AI provider returned an empty or unexpected response."
                                  : parsed_err;
        emit_simple_event(req->token, "error", req->request_id, "message",
                          ai_format_error(req->provider, req->endpoint, req->model, static_cast<int>(req->status_code),
                                          err_msg));
    }
    req->finished = true;
    free_request(req);
}

void read_next_chunk(ActiveRequest *req) {
    g_input_stream_read_async(req->stream, req->read_buf, kReadChunkSize, G_PRIORITY_DEFAULT, req->cancellable,
                              on_stream_read, req);
}

void on_soup_send_ready(GObject *source, GAsyncResult *res, gpointer user_data) {
    ActiveRequest *req = static_cast<ActiveRequest *>(user_data);
    GError *error = nullptr;
    GInputStream *stream = soup_session_send_finish(SOUP_SESSION(source), res, &error);

    if (g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED) || req->finished) {
        if (stream)
            g_object_unref(stream);
        g_clear_error(&error);
        free_request(req);
        return;
    }

    if (!stream) {
        std::string raw = error && error->message ? error->message : "Connection failed";
        g_clear_error(&error);
        req->finished = true;
        emit_simple_event(req->token, "error", req->request_id, "message",
                          ai_format_error(req->provider, req->endpoint, req->model, 0, raw));
        free_request(req);
        return;
    }

    req->stream = stream;
    req->status_code = soup_message_get_status(req->message);
    SoupMessageHeaders *headers = soup_message_get_response_headers(req->message);
    const char *content_type = headers ? soup_message_headers_get_content_type(headers, nullptr) : nullptr;
    req->is_sse = content_type && g_ascii_strcasecmp(content_type, "text/event-stream") == 0;
    if (headers && req->status_code == 429) {
        const char *retry_after = soup_message_headers_get_one(headers, "Retry-After");
        if (retry_after && *retry_after) {
            gint64 secs = g_ascii_strtoll(retry_after, nullptr, 10);
            if (secs > 0 && secs <= 3600)
                req->retry_after_seconds = static_cast<int>(secs);
        }
    }

    read_next_chunk(req);
}

void start_chat_request(RegisteredView *rec, const std::string &request_id, const std::vector<AiMessage> &messages) {
    cancel_view_request(rec);

    std::string provider = settings_ai_provider() ? settings_ai_provider() : KITE_DEFAULT_AI_PROVIDER;
    std::string endpoint = settings_ai_endpoint() ? settings_ai_endpoint() : KITE_DEFAULT_AI_ENDPOINT;
    std::string model = settings_ai_model() ? settings_ai_model() : KITE_DEFAULT_AI_MODEL;
    std::string api_key = settings_ai_api_key() ? settings_ai_api_key() : "";
    if (api_key.empty() && provider == "groq") {
        const gchar *env_key = g_getenv("GROQ_API_KEY");
        if (env_key && *env_key) {
            gchar *trimmed = g_strstrip(g_strdup(env_key));
            api_key = trimmed ? trimmed : "";
            g_free(trimmed);
        }
    }
    AiProviderPreset preset = ai_provider_preset(provider);

    if (endpoint.empty() ||
        (!g_str_has_prefix(endpoint.c_str(), "http://") && !g_str_has_prefix(endpoint.c_str(), "https://"))) {
        emit_simple_event(rec->token, "error", request_id, "message",
                          "Invalid AI endpoint URL. Configure a valid http:// or https:// endpoint in kite://settings.");
        return;
    }
    if (model.empty()) {
        emit_simple_event(rec->token, "error", request_id, "message",
                          "No AI model is configured. Set a model name in kite://settings.");
        return;
    }
    if (preset.requires_api_key && api_key.empty()) {
        emit_simple_event(
            rec->token, "error", request_id, "message",
            std::string("No API key configured for ") + preset.label +
                ". Add your free API key in kite://settings, or switch to Ollama for local offline chat.");
        return;
    }

    SoupMessage *msg = soup_message_new("POST", endpoint.c_str());
    if (!msg) {
        emit_simple_event(rec->token, "error", request_id, "message",
                          "Could not parse the AI endpoint URL. Check your endpoint in kite://settings.");
        return;
    }

    bool was_trimmed = false;
    std::vector<AiMessage> bounded =
        ai_trim_messages_to_budget(messages, ai_provider_token_budget(provider), &was_trimmed);
    if (was_trimmed) {
        emit_simple_event(rec->token, "notice", request_id, "message",
                          "Trimmed older messages or page text to stay within the provider's token rate limit.");
    }

    int max_tokens = ai_provider_max_output_tokens(provider);
    std::string body_json = ai_build_chat_request_json(model, bounded, true, max_tokens);
    GBytes *body_bytes = g_bytes_new(body_json.data(), body_json.size());
    soup_message_set_request_body_from_bytes(msg, "application/json", body_bytes);
    g_bytes_unref(body_bytes);

    SoupMessageHeaders *headers = soup_message_get_request_headers(msg);
    soup_message_headers_replace(headers, "Accept", "text/event-stream, application/json");
    if (!api_key.empty()) {
        std::string auth = "Bearer " + api_key;
        soup_message_headers_replace(headers, "Authorization", auth.c_str());
    }
    if (provider == "openrouter") {
        soup_message_headers_replace(headers, "HTTP-Referer", "https://kite.browser");
        soup_message_headers_replace(headers, "X-Title", "Kite Browser");
    }

    ActiveRequest *req = new ActiveRequest();
    req->token = rec->token;
    req->request_id = request_id;
    req->provider = provider;
    req->endpoint = endpoint;
    req->model = model;
    req->api_key = api_key;
    req->cancellable = g_cancellable_new();
    req->message = msg;
    rec->active_request = req;

    soup_session_send_async(get_soup_session(), msg, G_PRIORITY_DEFAULT, req->cancellable, on_soup_send_ready, req);
}

std::vector<AiMessage> parse_messages_array(JSCValue *val) {
    std::vector<AiMessage> messages;
    if (!val || !jsc_value_is_array(val))
        return messages;
    JSCValue *len_val = jsc_value_object_get_property(val, "length");
    gint32 raw_len = (len_val && jsc_value_is_number(len_val)) ? jsc_value_to_int32(len_val) : 0;
    if (len_val)
        g_object_unref(len_val);
    guint length = raw_len > 0 ? static_cast<guint>(raw_len) : 0;
    if (length > 64)
        length = 64;
    for (guint i = 0; i < length; ++i) {
        JSCValue *item = jsc_value_object_get_property_at_index(val, i);
        if (item && jsc_value_is_object(item)) {
            std::string role = jsc_prop_string(item, "role");
            std::string content = jsc_prop_string(item, "content");
            if (role == "system" || role == "user" || role == "assistant")
                messages.push_back({role, content});
        }
        if (item)
            g_object_unref(item);
    }
    return messages;
}

void on_ollama_warmup_done(GObject *source, GAsyncResult *res, gpointer user_data) {
    SoupMessage *msg = static_cast<SoupMessage *>(user_data);
    GError *error = nullptr;
    GBytes *bytes = soup_session_send_and_read_finish(SOUP_SESSION(source), res, &error);
    if (bytes)
        g_bytes_unref(bytes);
    g_clear_error(&error);
    if (msg)
        g_object_unref(msg);
}

void maybe_warmup_ollama() {
    const gchar *provider = settings_ai_provider();
    if (!provider || g_strcmp0(provider, "ollama") != 0)
        return;
    const gchar *endpoint = settings_ai_endpoint();
    const gchar *model = settings_ai_model();
    if (!endpoint || !*endpoint || !model || !*model)
        return;

    std::string warmup_url = ai_ollama_warmup_url(endpoint);
    if (warmup_url.empty())
        return;

    std::string key = warmup_url + "|" + model;
    gint64 now = g_get_monotonic_time();
    if (key == last_warmup_key && (now - last_warmup_time_us) < kWarmupCooldownUs)
        return;

    SoupMessage *msg = soup_message_new("POST", warmup_url.c_str());
    if (!msg)
        return;

    last_warmup_key = key;
    last_warmup_time_us = now;

    std::string body_json = ai_build_ollama_warmup_json(model);
    GBytes *body_bytes = g_bytes_new(body_json.data(), body_json.size());
    soup_message_set_request_body_from_bytes(msg, "application/json", body_bytes);
    g_bytes_unref(body_bytes);

    soup_session_send_and_read_async(get_soup_session(), msg, G_PRIORITY_LOW, nullptr, on_ollama_warmup_done, msg);
}

void emit_history_list(const std::string &token, const std::string &query = {}) {
    RegisteredView *rec = lookup_view(token);
    if (!rec)
        return;
    std::vector<AiChatRecord> chats = webview_is_incognito(rec->view) ? std::vector<AiChatRecord>{} : ai_chat_db_list(30, query);
    GString *out = g_string_sized_new(256);
    g_string_append(out, "{\"type\":\"history_list\",\"chats\":[");
    for (size_t i = 0; i < chats.size(); ++i) {
        if (i > 0)
            g_string_append_c(out, ',');
        g_string_append(out, "{\"id\":");
        append_json_escaped(out, chats[i].id);
        g_string_append(out, ",\"title\":");
        append_json_escaped(out, chats[i].title);
        g_string_append_printf(out, ",\"updatedAt\":%" G_GINT64_FORMAT "}", chats[i].updated_at);
    }
    g_string_append(out, "]}");
    std::string json(out->str, out->len);
    g_string_free(out, TRUE);
    dispatch_event(rec->view, json);
}

void send_sidebar_context(const std::string &token, bool summarize) {
    auto &selection = browser().pending_selection;
    if (selection.empty()) {
        start_page_context_extraction(token, summarize);
        return;
    }
    GString *json = g_string_new("{\"type\":\"page_context\",\"title\":\"Selection\",\"selection\":");
    append_json_escaped(json, ai_truncate_page_context(selection, kMaxSelectionChars));
    selection.clear();
    g_string_append(json, summarize ? ",\"autoSummarize\":true}" : "}");
    dispatch_event(browser().ai_webview, json->str);
    g_string_free(json, TRUE);
}

void on_kite_ai_message(WebKitUserContentManager *, WebKitJavascriptResult *js_result, gpointer) {
    if (!js_result)
        return;
    JSCValue *value = webkit_javascript_result_get_js_value(js_result);
    if (!value || !jsc_value_is_object(value))
        return;

    std::string token = jsc_prop_string(value, "token");
    std::string action = jsc_prop_string(value, "action");
    if (token.empty() || action.empty())
        return;

    RegisteredView *rec = lookup_view(token);
    if (!rec)
        return;

    WindowScope scope(GTK_WIDGET(rec->view));
    if (action == "ready") {
        maybe_warmup_ollama();
        if (rec->view == browser().ai_webview && !browser().pending_sidebar_action.empty()) {
            bool auto_summarize = browser().pending_sidebar_action == "summarize";
            browser().pending_sidebar_action.clear();
            send_sidebar_context(token, auto_summarize);
        }
        return;
    }

    if (action == "chat") {
        std::string request_id = jsc_prop_string(value, "requestId");
        JSCValue *msgs_val = jsc_value_object_get_property(value, "messages");
        std::vector<AiMessage> messages = parse_messages_array(msgs_val);
        if (msgs_val)
            g_object_unref(msgs_val);
        if (!messages.empty())
            start_chat_request(rec, request_id, messages);
        return;
    }

    if (action == "cancel") {
        cancel_view_request(rec);
        return;
    }

    if (action == "page_context") {
        JSCValue *auto_val = jsc_value_object_get_property(value, "autoSummarize");
        bool auto_summarize = auto_val && jsc_value_is_boolean(auto_val) && jsc_value_to_boolean(auto_val) != FALSE;
        if (auto_val)
            g_object_unref(auto_val);
        start_page_context_extraction(token, auto_summarize);
        return;
    }

    if (action == "set_model") {
        std::string new_model = jsc_prop_string(value, "model");
        if (!new_model.empty()) {
            settings_set_ai_model(new_model.c_str());
            save_settings();
            emit_simple_event(token, "model_updated", "", "model",
                              settings_ai_model() ? settings_ai_model() : new_model);
        }
        return;
    }

    if (action == "set_persona") {
        std::string persona = jsc_prop_string(value, "persona");
        if (!persona.empty()) {
            settings_set_ai_persona(persona.c_str());
            save_settings();
        }
        return;
    }

    if (action == "set_font_size") {
        std::string size = jsc_prop_string(value, "fontSize");
        if (!size.empty()) {
            settings_set_ai_font_size(size.c_str());
            save_settings();
        }
        return;
    }

    if (action == "discover") {
        ActiveRequest request;
        request.token = token;
        request.request_id = "discover";
        request.endpoint = settings_ai_endpoint();
        request.api_key = settings_ai_api_key() ? settings_ai_api_key() : "";
        if (request.api_key.empty() && g_strcmp0(settings_ai_provider(), "groq") == 0 && g_getenv("GROQ_API_KEY"))
            request.api_key = g_getenv("GROQ_API_KEY");
        fetch_available_models_for_error(&request, "Model discovery failed.");
        return;
    }
    if (action == "export_chat") {
        auto content = jsc_prop_string(value, "content");
        GtkWidget *dialog = gtk_file_chooser_dialog_new("Export conversation", GTK_WINDOW(browser().main_window),
            GTK_FILE_CHOOSER_ACTION_SAVE, "Cancel", GTK_RESPONSE_CANCEL, "Save", GTK_RESPONSE_ACCEPT, nullptr);
        auto *chooser = GTK_FILE_CHOOSER(dialog);
        gtk_file_chooser_set_current_name(chooser, "kite-chat.json");
        gtk_file_chooser_set_do_overwrite_confirmation(chooser, TRUE);
        if (gtk_dialog_run(GTK_DIALOG(dialog)) == GTK_RESPONSE_ACCEPT) {
            g_autofree char *path = gtk_file_chooser_get_filename(chooser);
            g_autoptr(GError) failure = nullptr;
            bool ok = path && g_file_set_contents_full(path, content.data(), content.size(),
                G_FILE_SET_CONTENTS_CONSISTENT, 0600, &failure);
            emit_simple_event(token, "export_result", "", "message",
                              ok ? "Chat exported." : failure ? failure->message : "Export failed.");
        }
        gtk_widget_destroy(dialog);
        return;
    }
    if (action == "history_list") {
        emit_history_list(token, jsc_prop_string(value, "query"));
        return;
    }

    if (action == "history_save") {
        if (!webview_is_incognito(rec->view)) {
            std::string id = jsc_prop_string(value, "id");
            std::string title = jsc_prop_string(value, "title");
            std::string messages_json = jsc_prop_string(value, "messagesJson");
            if (!id.empty() && !messages_json.empty()) {
                ai_chat_db_save(id, title, messages_json);
                emit_history_list(token);
            }
        }
        return;
    }

    if (action == "history_load") {
        std::string id = jsc_prop_string(value, "id");
        AiChatRecord record;
        if (!webview_is_incognito(rec->view) && ai_chat_db_get(id, record)) {
            GString *out = g_string_sized_new(256);
            g_string_append(out, "{\"type\":\"history_loaded\",\"id\":");
            append_json_escaped(out, record.id);
            g_string_append(out, ",\"title\":");
            append_json_escaped(out, record.title);
            g_string_append(out, ",\"messagesJson\":");
            append_json_escaped(out, record.messages_json);
            g_string_append_c(out, '}');
            std::string json(out->str, out->len);
            g_string_free(out, TRUE);
            dispatch_event(rec->view, json);
        }
        return;
    }

    if (action == "history_delete") {
        if (!webview_is_incognito(rec->view)) {
            std::string id = jsc_prop_string(value, "id");
            if (!id.empty()) {
                ai_chat_db_delete(id);
                emit_history_list(token);
            }
        }
        return;
    }

    if (action == "open_settings") {
        create_new_tab(KITE_SETTINGS_URL);
        return;
    }

    if (action == "open_tab") {
        create_new_tab(KITE_AI_URL);
        return;
    }

    if (action == "close_sidebar") {
        if (ai_sidebar_active())
            toggle_ai_sidebar();
        return;
    }
}

void attach_manager(WebKitUserContentManager *manager) {
    if (!manager || registered_managers.count(manager))
        return;
    registered_managers.insert(manager);
    g_signal_connect(manager, "script-message-received::kiteAi", G_CALLBACK(on_kite_ai_message), nullptr);
    webkit_user_content_manager_register_script_message_handler(manager, "kiteAi");
}

void trigger_sidebar_page_action(bool auto_summarize, const std::string &selection = {}) {
    browser().pending_selection = selection;
    show_ai_sidebar();
    if (!browser().ai_webview)
        return;

    auto it = token_by_view.find(browser().ai_webview);
    if (it != token_by_view.end() && !webkit_web_view_is_loading(browser().ai_webview)) {
        browser().pending_sidebar_action.clear();
        send_sidebar_context(it->second, auto_summarize);
    } else {
        browser().pending_sidebar_action = auto_summarize ? "summarize" : "ask";
    }
}

} // namespace

void ai_chat_init() {
    attach_manager(adblock_content_manager());
    attach_manager(adblock_private_content_manager());
}

std::string ai_chat_register_view(WebKitWebView *web_view) {
    ai_chat_init();
    if (!web_view)
        return "";

    auto existing = token_by_view.find(web_view);
    if (existing != token_by_view.end()) {
        auto rec_it = views_by_token.find(existing->second);
        if (rec_it != views_by_token.end()) {
            cancel_view_request(rec_it->second);
            delete rec_it->second;
            views_by_token.erase(rec_it);
        }
        token_by_view.erase(existing);
    } else {
        g_object_weak_ref(G_OBJECT(web_view), on_view_destroyed, nullptr);
    }

    gchar *uuid = g_uuid_string_random();
    std::string token = uuid ? uuid : "";
    g_free(uuid);

    RegisteredView *rec = new RegisteredView();
    rec->view = web_view;
    rec->token = token;
    views_by_token[token] = rec;
    token_by_view[web_view] = token;
    return token;
}

void ai_chat_note_active_view(WebKitWebView *web_view) {
    if (!is_extractable_page_view(web_view, nullptr))
        return;
    if (last_content_view == web_view)
        return;
    if (last_content_view)
        g_object_weak_unref(G_OBJECT(last_content_view), on_last_content_view_destroyed, nullptr);
    last_content_view = web_view;
    g_object_weak_ref(G_OBJECT(last_content_view), on_last_content_view_destroyed, nullptr);
}

void ai_chat_summarize_active_page() {
    trigger_sidebar_page_action(true);
}

void ai_chat_ask_about_active_page() {
    trigger_sidebar_page_action(false);
}

void ai_chat_selection(const std::string &text, bool summarize) {
    trigger_sidebar_page_action(summarize, text);
}
