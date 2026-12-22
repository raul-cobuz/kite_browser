#include "ai_logic.h"

#include <glib.h>
#include <jsc/jsc.h>

#include <algorithm>
#include <string>
#include <vector>

#include "secrets.h"

namespace {

struct ThreadJscContext {
    JSCContext *ctx = nullptr;
    ~ThreadJscContext() {
        if (ctx)
            g_object_unref(ctx);
    }
    JSCContext *get() {
        if (!ctx)
            ctx = jsc_context_new();
        jsc_context_clear_exception(ctx);
        return ctx;
    }
};

JSCContext *shared_jsc_context() {
    thread_local ThreadJscContext holder;
    return holder.get();
}

void append_json_string(GString *out, const std::string &text) {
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

std::string extract_error_message(JSCValue *root) {
    if (!root || !jsc_value_is_object(root))
        return "";
    JSCValue *err = jsc_value_object_get_property(root, "error");
    std::string message;
    if (err) {
        if (jsc_value_is_string(err)) {
            gchar *text = jsc_value_to_string(err);
            if (text) {
                message = text;
                g_free(text);
            }
        } else if (jsc_value_is_object(err)) {
            message = jsc_prop_string(err, "message");
            if (message.empty())
                message = jsc_prop_string(err, "status");
        }
        g_object_unref(err);
    }
    if (message.empty())
        message = jsc_prop_string(root, "message");
    return message;
}

std::string extract_choice_content(JSCValue *root, const char *container_key) {
    if (!root || !jsc_value_is_object(root))
        return "";
    JSCValue *choices = jsc_value_object_get_property(root, "choices");
    std::string content;
    if (choices && jsc_value_is_array(choices)) {
        JSCValue *first = jsc_value_object_get_property_at_index(choices, 0);
        if (first && jsc_value_is_object(first)) {
            JSCValue *container = jsc_value_object_get_property(first, container_key);
            if (container && jsc_value_is_object(container)) {
                content = jsc_prop_string(container, "content");
            }
            if (container)
                g_object_unref(container);
        }
        if (first)
            g_object_unref(first);
    }
    if (choices)
        g_object_unref(choices);
    return content;
}

std::string trim_copy(const std::string &s) {
    size_t start = 0;
    while (start < s.size() && (s[start] == ' ' || s[start] == '\t' || s[start] == '\r' || s[start] == '\n'))
        start++;
    size_t end = s.size();
    while (end > start && (s[end - 1] == ' ' || s[end - 1] == '\t' || s[end - 1] == '\r' || s[end - 1] == '\n'))
        end--;
    return s.substr(start, end - start);
}

} // namespace

const char *ai_normalize_provider(const char *provider) {
    if (provider) {
        for (const auto &preset : ai_provider_presets()) {
            if (g_ascii_strcasecmp(provider, preset.id) == 0)
                return preset.id;
        }
    }
    return KITE_DEFAULT_AI_PROVIDER;
}

const std::vector<AiProviderPreset> &ai_provider_presets() {
    static const std::vector<AiProviderPreset> presets = {
        {
            "groq",
            "Groq (Free Tier)",
            "https://api.groq.com/openai/v1/chat/completions",
            "openai/gpt-oss-20b",
            true,
            "Fast cloud inference with a free API key from console.groq.com (e.g. openai/gpt-oss-20b).",
        },
        {
            "ollama",
            "Ollama (Local, Free)",
            "http://localhost:11434/v1/chat/completions",
            "llama3.2",
            false,
            "100% free & offline. Run `ollama serve` and `ollama pull llama3.2` locally; no API key required.",
        },
        {
            "openrouter",
            "OpenRouter (:free models)",
            "https://openrouter.ai/api/v1/chat/completions",
            "meta-llama/llama-3.3-70b-instruct:free",
            true,
            "Free community models (suffix `:free`) with a free key from openrouter.ai.",
        },
        {
            "gemini",
            "Google Gemini (Free Tier)",
            "https://generativelanguage.googleapis.com/v1beta/openai/chat/completions",
            "gemini-2.5-flash",
            true,
            "OpenAI-compatible Gemini endpoint with a free API key from Google AI Studio.",
        },
        {
            "custom",
            "Custom OpenAI-compatible",
            "http://localhost:8080/v1/chat/completions",
            "local-model",
            false,
            "Any local or remote OpenAI `/v1/chat/completions` server (LM Studio, llama-server, Jan, etc.).",
        },
    };
    return presets;
}

AiProviderPreset ai_provider_preset(const std::string &provider) {
    const char *normalized = ai_normalize_provider(provider.c_str());
    for (const auto &preset : ai_provider_presets()) {
        if (g_strcmp0(preset.id, normalized) == 0)
            return preset;
    }
    return ai_provider_presets().front();
}

std::string ai_build_chat_request_json(const std::string &model, const std::vector<AiMessage> &messages, bool stream,
                                       int max_tokens) {
    GString *out = g_string_sized_new(512);
    g_string_append(out, "{\"model\":");
    append_json_string(out, model);
    g_string_append(out, ",\"stream\":");
    g_string_append(out, stream ? "true" : "false");
    if (max_tokens > 0)
        g_string_append_printf(out, ",\"max_tokens\":%d", max_tokens);
    g_string_append(out, ",\"messages\":[");
    bool first = true;
    for (const auto &msg : messages) {
        if (msg.role.empty())
            continue;
        if (!first)
            g_string_append_c(out, ',');
        first = false;
        g_string_append(out, "{\"role\":");
        append_json_string(out, msg.role);
        g_string_append(out, ",\"content\":");
        append_json_string(out, msg.content);
        g_string_append_c(out, '}');
    }
    g_string_append(out, "]}");
    std::string json(out->str, out->len);
    g_string_free(out, TRUE);
    return json;
}

bool ai_parse_sse_line(const std::string &line, std::string &delta_out, std::string &error_out, bool &done_out) {
    delta_out.clear();
    error_out.clear();
    done_out = false;

    std::string trimmed = trim_copy(line);
    if (trimmed.empty() || trimmed[0] == ':')
        return false;
    if (trimmed.rfind("data:", 0) != 0)
        return false;

    std::string payload = trim_copy(trimmed.substr(5));
    if (payload.empty())
        return false;
    if (payload == "[DONE]") {
        done_out = true;
        return true;
    }

    JSCContext *ctx = shared_jsc_context();
    JSCValue *root = jsc_value_new_from_json(ctx, payload.c_str());
    JSCException *exc = jsc_context_get_exception(ctx);
    bool parsed = false;
    if (!exc && root && jsc_value_is_object(root)) {
        std::string err = extract_error_message(root);
        if (!err.empty()) {
            error_out = err;
            parsed = true;
        } else {
            delta_out = extract_choice_content(root, "delta");
            if (delta_out.empty())
                delta_out = extract_choice_content(root, "message");
            parsed = true;
        }
    }
    if (root)
        g_object_unref(root);
    jsc_context_clear_exception(ctx);
    return parsed;
}

bool ai_parse_json_response(const std::string &body, std::string &content_out, std::string &error_out) {
    content_out.clear();
    error_out.clear();
    std::string trimmed = trim_copy(body);
    if (trimmed.empty())
        return false;

    JSCContext *ctx = shared_jsc_context();
    JSCValue *root = jsc_value_new_from_json(ctx, trimmed.c_str());
    JSCException *exc = jsc_context_get_exception(ctx);
    bool ok = false;
    if (!exc && root && jsc_value_is_object(root)) {
        std::string err = extract_error_message(root);
        if (!err.empty()) {
            error_out = err;
        } else {
            content_out = extract_choice_content(root, "message");
            if (content_out.empty())
                content_out = extract_choice_content(root, "delta");
            ok = !content_out.empty();
        }
    }
    if (root)
        g_object_unref(root);
    jsc_context_clear_exception(ctx);
    return ok;
}

std::string ai_truncate_page_context(const std::string &text, size_t max_chars) {
    if (text.empty() || max_chars == 0)
        return "";

    std::string cleaned;
    cleaned.reserve(std::min(text.size(), max_chars * 2));

    bool prev_space = false;
    int newline_run = 0;
    for (size_t i = 0; i < text.size(); ++i) {
        unsigned char c = static_cast<unsigned char>(text[i]);
        if (c == '\r')
            continue;
        if (c == '\n') {
            if (!cleaned.empty() && cleaned.back() == ' ')
                cleaned.pop_back();
            if (newline_run < 2 && !cleaned.empty()) {
                cleaned.push_back('\n');
                newline_run++;
            }
            prev_space = false;
        } else if (c == ' ' || c == '\t' || c == '\f' || c == '\v') {
            if (!cleaned.empty() && newline_run == 0 && !prev_space) {
                cleaned.push_back(' ');
                prev_space = true;
            }
        } else {
            cleaned.push_back(static_cast<char>(c));
            prev_space = false;
            newline_run = 0;
        }
    }

    cleaned = trim_copy(cleaned);
    if (cleaned.empty())
        return "";

    // Truncate by Unicode characters so we never split a multibyte UTF-8 sequence.
    const gchar *start = cleaned.c_str();
    const gchar *p = start;
    size_t count = 0;
    while (*p && count < max_chars) {
        p = g_utf8_next_char(p);
        count++;
    }
    if (!*p)
        return cleaned;

    std::string truncated(start, static_cast<size_t>(p - start));
    truncated = trim_copy(truncated);
    truncated += "\n\n[Truncated]";
    return truncated;
}

std::string ai_format_error(const std::string &provider, const std::string &endpoint, const std::string &model,
                            int http_status, const std::string &raw_error, int retry_after_seconds) {
    AiProviderPreset preset = ai_provider_preset(provider);
    std::string message;

    if (http_status == 401 || http_status == 403) {
        message = std::string("Authentication failed (HTTP ") + std::to_string(http_status) + ") for " + preset.label +
                  ". Check your API key in kite://settings" + (raw_error.empty() ? "." : ": " + raw_error);
    } else if (http_status == 404) {
        if (std::string(preset.id) == "ollama") {
            message = "Ollama returned 404 for model \"" + model + "\". Make sure the model is installed (`ollama pull " +
                      model + "`) and the endpoint is `" + endpoint + "`.";
        } else {
            message = "Endpoint or model not found (HTTP 404). Check the endpoint and model \"" + model +
                      "\" in kite://settings" + (raw_error.empty() ? "." : ": " + raw_error);
        }
    } else if (http_status == 429) {
        std::string wait_hint = retry_after_seconds > 0
                                    ? (" Try again in " + std::to_string(retry_after_seconds) + "s")
                                    : " Wait a moment";
        message = "Rate limit reached (HTTP 429) on " + std::string(preset.label) + "." + wait_hint +
                  ", clear old chat turns, or switch provider/model in kite://settings" +
                  (raw_error.empty() ? "." : ": " + raw_error);
    } else if (http_status >= 400) {
        message = "Provider returned HTTP " + std::to_string(http_status) +
                  (raw_error.empty() ? "." : ": " + raw_error);
    } else if (std::string(preset.id) == "ollama") {
        message = "Could not connect to Ollama at " + endpoint +
                  ". Make sure Ollama is running (`ollama serve`) and `" + model +
                  "` is available (`ollama pull " + model + "`), or configure a cloud provider in kite://settings.";
        if (!raw_error.empty())
            message += " (" + raw_error + ")";
    } else if (!raw_error.empty()) {
        message = "Request to " + std::string(preset.label) + " failed: " + raw_error;
    } else {
        message = "Could not reach " + endpoint + ". Check your internet connection and AI settings in kite://settings.";
    }

    return kite_redact_secrets(message);
}

std::string ai_ollama_warmup_url(const std::string &endpoint) {
    if (endpoint.empty())
        return "";
    GError *error = nullptr;
    GUri *uri = g_uri_parse(endpoint.c_str(), G_URI_FLAGS_NONE, &error);
    if (!uri) {
        g_clear_error(&error);
        return "";
    }
    const gchar *scheme = g_uri_get_scheme(uri);
    const gchar *host = g_uri_get_host(uri);
    gint port = g_uri_get_port(uri);
    std::string result;
    if (scheme && host && *host &&
        (g_ascii_strcasecmp(scheme, "http") == 0 || g_ascii_strcasecmp(scheme, "https") == 0)) {
        result = std::string(scheme) + "://";
        if (std::string(host).find(':') != std::string::npos)
            result += "[" + std::string(host) + "]";
        else
            result += host;
        if (port > 0)
            result += ":" + std::to_string(port);
        result += "/api/generate";
    }
    g_uri_unref(uri);
    return result;
}

std::string ai_build_ollama_warmup_json(const std::string &model) {
    GString *out = g_string_sized_new(96);
    g_string_append(out, "{\"model\":");
    append_json_string(out, model);
    g_string_append(out, ",\"prompt\":\"\",\"keep_alive\":\"10m\"}");
    std::string json(out->str, out->len);
    g_string_free(out, TRUE);
    return json;
}

namespace {

bool is_non_chat_model_id(const std::string &id) {
    gchar *lower = g_ascii_strdown(id.c_str(), -1);
    std::string s = lower ? lower : "";
    g_free(lower);
    return s.find("whisper") != std::string::npos || s.find("prompt-guard") != std::string::npos ||
           s.find("safeguard") != std::string::npos || s.find("orpheus") != std::string::npos ||
           s.find("tts") != std::string::npos || s.find("embed") != std::string::npos;
}

} // namespace

std::string ai_models_list_url(const std::string &endpoint) {
    if (endpoint.empty())
        return "";
    GError *error = nullptr;
    GUri *uri = g_uri_parse(endpoint.c_str(), G_URI_FLAGS_NONE, &error);
    if (!uri) {
        g_clear_error(&error);
        return "";
    }
    const gchar *scheme = g_uri_get_scheme(uri);
    const gchar *host = g_uri_get_host(uri);
    const gchar *path = g_uri_get_path(uri);
    gint port = g_uri_get_port(uri);
    std::string result;
    if (scheme && host && *host && path &&
        (g_ascii_strcasecmp(scheme, "http") == 0 || g_ascii_strcasecmp(scheme, "https") == 0)) {
        std::string p = path;
        const std::string suffix = "/chat/completions";
        if (p.size() >= suffix.size() && p.compare(p.size() - suffix.size(), suffix.size(), suffix) == 0) {
            p.replace(p.size() - suffix.size(), suffix.size(), "/models");
            result = std::string(scheme) + "://";
            if (std::string(host).find(':') != std::string::npos)
                result += "[" + std::string(host) + "]";
            else
                result += host;
            if (port > 0)
                result += ":" + std::to_string(port);
            result += p;
        }
    }
    g_uri_unref(uri);
    return result;
}

std::vector<std::string> ai_parse_models_response(const std::string &body) {
    std::vector<std::string> chat_models;
    std::vector<std::string> all_models;
    std::string trimmed = trim_copy(body);
    if (trimmed.empty())
        return chat_models;

    JSCContext *ctx = shared_jsc_context();
    JSCValue *root = jsc_value_new_from_json(ctx, trimmed.c_str());
    JSCException *exc = jsc_context_get_exception(ctx);
    if (!exc && root && jsc_value_is_object(root)) {
        JSCValue *data = jsc_value_object_get_property(root, "data");
        if (data && jsc_value_is_array(data)) {
            JSCValue *len_val = jsc_value_object_get_property(data, "length");
            gint32 len = (len_val && jsc_value_is_number(len_val)) ? jsc_value_to_int32(len_val) : 0;
            if (len_val)
                g_object_unref(len_val);
            len = std::min(len, 128);
            for (gint32 i = 0; i < len; ++i) {
                JSCValue *item = jsc_value_object_get_property_at_index(data, static_cast<guint>(i));
                if (item && jsc_value_is_object(item)) {
                    std::string id = jsc_prop_string(item, "id");
                    if (!id.empty()) {
                        all_models.push_back(id);
                        if (!is_non_chat_model_id(id))
                            chat_models.push_back(id);
                    }
                }
                if (item)
                    g_object_unref(item);
            }
        }
        if (data)
            g_object_unref(data);
    }
    if (root)
        g_object_unref(root);
    jsc_context_clear_exception(ctx);
    return !chat_models.empty() ? chat_models : all_models;
}

size_t ai_estimate_tokens(const std::string &text) {
    if (text.empty())
        return 0;
    // Conservative ~3.5 bytes/token estimate (ceiling) to stay safely under TPM caps.
    return (text.size() * 2 + 6) / 7;
}

size_t ai_provider_token_budget(const std::string &provider) {
    std::string id = ai_normalize_provider(provider.c_str());
    if (id == "groq")
        return 5500;
    if (id == "ollama")
        return 6000;
    if (id == "openrouter")
        return 12000;
    if (id == "gemini")
        return 24000;
    return 8000;
}

int ai_provider_max_output_tokens(const std::string &provider) {
    std::string id = ai_normalize_provider(provider.c_str());
    if (id == "groq")
        return 1536;
    return 0;
}

namespace {

size_t message_tokens(const AiMessage &msg) {
    return 4 + ai_estimate_tokens(msg.content);
}

std::string truncate_to_token_limit(const std::string &text, size_t max_tokens) {
    if (max_tokens == 0)
        return "";
    // Convert token budget back into an approximate UTF-8 character budget (~3 chars/token).
    size_t max_chars = max_tokens > 8 ? (max_tokens - 6) * 3 : max_tokens * 2;
    return ai_truncate_page_context(text, std::max<size_t>(max_chars, 32));
}

} // namespace

std::vector<AiMessage> ai_trim_messages_to_budget(const std::vector<AiMessage> &messages, size_t max_input_tokens,
                                                  bool *trimmed_out) {
    if (trimmed_out)
        *trimmed_out = false;
    if (messages.empty() || max_input_tokens == 0)
        return messages;

    size_t total = 0;
    for (const auto &m : messages)
        total += message_tokens(m);
    if (total <= max_input_tokens)
        return messages;

    if (trimmed_out)
        *trimmed_out = true;

    std::vector<AiMessage> system_msgs;
    std::vector<AiMessage> convo_msgs;
    for (const auto &m : messages) {
        if (m.role == "system")
            system_msgs.push_back(m);
        else
            convo_msgs.push_back(m);
    }

    std::vector<AiMessage> result;
    size_t used = 0;

    // 1. Keep the primary system instruction intact when present.
    if (!system_msgs.empty()) {
        AiMessage primary = system_msgs[0];
        size_t cost = message_tokens(primary);
        if (cost > max_input_tokens / 4) {
            primary.content = truncate_to_token_limit(primary.content, std::max<size_t>(max_input_tokens / 4, 32));
            cost = message_tokens(primary);
        }
        result.push_back(std::move(primary));
        used += cost;
    }

    // 2. Reserve room for at least the latest user message, then cap secondary system context (page text).
    AiMessage latest;
    bool has_latest = !convo_msgs.empty();
    if (has_latest)
        latest = convo_msgs.back();
    size_t min_latest_reserve = has_latest ? std::min(message_tokens(latest), std::max<size_t>(max_input_tokens / 3, 64)) : 0;

    for (size_t i = 1; i < system_msgs.size(); ++i) {
        size_t available = (used + min_latest_reserve < max_input_tokens)
                               ? (max_input_tokens - used - min_latest_reserve)
                               : 0;
        if (available < 32)
            break;
        size_t context_cap = std::max<size_t>((available * 3) / 4, 32);
        AiMessage ctx_msg = system_msgs[i];
        if (message_tokens(ctx_msg) > context_cap)
            ctx_msg.content = truncate_to_token_limit(ctx_msg.content, context_cap);
        used += message_tokens(ctx_msg);
        result.push_back(std::move(ctx_msg));
    }

    // 3. Keep the latest message and as many recent prior turns as fit within the remaining budget.
    if (has_latest) {
        std::vector<AiMessage> kept_tail;
        size_t remaining = used < max_input_tokens ? (max_input_tokens - used) : 0;
        if (message_tokens(latest) > remaining && remaining > 0)
            latest.content = truncate_to_token_limit(latest.content, remaining);
        size_t latest_cost = message_tokens(latest);
        kept_tail.push_back(std::move(latest));
        used += latest_cost;

        for (size_t i = convo_msgs.size() - 1; i-- > 0;) {
            size_t cost = message_tokens(convo_msgs[i]);
            if (used + cost > max_input_tokens)
                break;
            kept_tail.push_back(convo_msgs[i]);
            used += cost;
        }
        for (auto it = kept_tail.rbegin(); it != kept_tail.rend(); ++it)
            result.push_back(std::move(*it));
    }

    return result;
}

const std::vector<AiPersonaPreset> &ai_persona_presets() {
    static const std::vector<AiPersonaPreset> personas = {
        {
            "concise",
            "Concise",
            "You are Kite AI, a concise and helpful assistant built into Kite Browser. Answer clearly and directly.",
        },
        {
            "developer",
            "Developer",
            "You are Kite AI in Developer mode. Provide accurate, idiomatic code, brief technical explanations, and call out edge cases clearly.",
        },
        {
            "tutor",
            "Tutor",
            "You are Kite AI in Tutor mode. Explain concepts step by step with simple analogies and concrete examples.",
        },
        {
            "translator",
            "Translator",
            "You are Kite AI in Translator mode. Translate accurately while preserving tone, idioms, and formatting.",
        },
        {
            "writer",
            "Writer",
            "You are Kite AI in Writer mode. Help draft, refine, and polish prose with clear structure and natural tone.",
        },
    };
    return personas;
}

const char *ai_normalize_persona(const char *persona) {
    if (persona) {
        for (const auto &p : ai_persona_presets()) {
            if (g_ascii_strcasecmp(persona, p.id) == 0)
                return p.id;
        }
    }
    return KITE_DEFAULT_AI_PERSONA;
}

AiPersonaPreset ai_persona_preset(const std::string &persona) {
    const char *id = ai_normalize_persona(persona.c_str());
    for (const auto &p : ai_persona_presets()) {
        if (g_strcmp0(p.id, id) == 0)
            return p;
    }
    return ai_persona_presets().front();
}

const char *ai_normalize_font_size(const char *font_size) {
    if (font_size) {
        if (g_ascii_strcasecmp(font_size, "small") == 0)
            return "small";
        if (g_ascii_strcasecmp(font_size, "large") == 0)
            return "large";
    }
    return KITE_DEFAULT_AI_FONT_SIZE;
}
