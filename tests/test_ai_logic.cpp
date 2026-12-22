#include "ai_logic.h"

#include <glib.h>
#include <jsc/jsc.h>

#include <cstdio>
#include <string>
#include <vector>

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
    expect_str(ai_normalize_provider(nullptr), "groq", "null provider defaults to groq");
    expect_str(ai_normalize_provider("unknown"), "groq", "unknown provider defaults to groq");
    expect_str(ai_normalize_provider("GROQ"), "groq", "provider normalization is case-insensitive");
    expect_str(ai_normalize_provider("Ollama"), "ollama", "ollama normalized");
    expect_str(ai_normalize_provider("OpenRouter"), "openrouter", "openrouter normalized");
    expect_str(ai_normalize_provider("Gemini"), "gemini", "gemini normalized");
    expect_str(ai_normalize_provider("custom"), "custom", "custom normalized");

    AiProviderPreset ollama = ai_provider_preset("ollama");
    expect_str(ollama.default_endpoint, "http://localhost:11434/v1/chat/completions", "ollama default endpoint");
    expect_str(ollama.default_model, "llama3.2", "ollama default model");
    check(!ollama.requires_api_key, "ollama does not require an API key");

    AiProviderPreset groq = ai_provider_preset("groq");
    expect_str(groq.default_endpoint, KITE_DEFAULT_AI_ENDPOINT, "groq default endpoint");
    expect_str(groq.default_model, KITE_DEFAULT_AI_MODEL, "groq default model");
    check(groq.requires_api_key, "groq requires an API key");
    check(std::string(groq.default_endpoint).find("groq.com") != std::string::npos, "groq endpoint set");

    // Request JSON serialization and round-trip via JSC.
    std::vector<AiMessage> messages = {
        {"system", "Be concise."},
        {"user", "Quote \"hi\" \\ line1\nline2\tăîâșț"},
    };
    std::string req_json = ai_build_chat_request_json("llama3.2", messages, true);
    JSCContext *ctx = jsc_context_new();
    JSCValue *parsed = jsc_value_new_from_json(ctx, req_json.c_str());
    check(parsed && !jsc_context_get_exception(ctx) && jsc_value_is_object(parsed),
          "chat request JSON parses cleanly");
    if (parsed) {
        JSCValue *model_val = jsc_value_object_get_property(parsed, "model");
        gchar *model_str = jsc_value_to_string(model_val);
        expect_str(model_str ? model_str : "", "llama3.2", "serialized model matches");
        g_free(model_str);
        g_object_unref(model_val);

        JSCValue *stream_val = jsc_value_object_get_property(parsed, "stream");
        check(jsc_value_is_boolean(stream_val) && jsc_value_to_boolean(stream_val), "stream=true serialized");
        g_object_unref(stream_val);
        g_object_unref(parsed);
    }
    g_object_unref(ctx);

    // SSE line parsing.
    std::string delta, err;
    bool done = false;
    check(!ai_parse_sse_line("", delta, err, done), "empty SSE line ignored");
    check(!ai_parse_sse_line(": keep-alive", delta, err, done), "SSE comment ignored");
    check(!ai_parse_sse_line("event: message", delta, err, done), "non-data SSE line ignored");

    check(ai_parse_sse_line("data: {\"choices\":[{\"delta\":{\"content\":\"Hello \"}}]}", delta, err, done),
          "SSE delta parsed");
    expect_str(delta, "Hello ", "SSE delta text extracted");
    check(err.empty() && !done, "SSE delta has no error and is not done");

    check(ai_parse_sse_line("data: [DONE]\r", delta, err, done), "SSE [DONE] parsed");
    check(done && delta.empty() && err.empty(), "SSE [DONE] sets done flag");

    check(ai_parse_sse_line("data: {\"error\":{\"message\":\"Invalid key\"}}", delta, err, done),
          "SSE error payload parsed");
    expect_str(err, "Invalid key", "SSE error message extracted");

    // Reused JSCContext must clear exceptions after invalid JSON.
    check(!ai_parse_sse_line("data: {malformed-json", delta, err, done), "malformed SSE JSON returns false");
    check(ai_parse_sse_line("data: {\"choices\":[{\"delta\":{\"content\":\"Recovered\"}}]}", delta, err, done),
          "valid SSE JSON parses cleanly after malformed JSON");
    expect_str(delta, "Recovered", "recovered delta content matches");

    // Ollama warm-up URL & payload helpers.
    expect_str(ai_ollama_warmup_url("http://localhost:11434/v1/chat/completions"),
               "http://localhost:11434/api/generate", "localhost Ollama warm-up URL");
    expect_str(ai_ollama_warmup_url("https://ollama.example.com/v1/chat/completions"),
               "https://ollama.example.com/api/generate", "HTTPS Ollama warm-up URL");
    expect_str(ai_ollama_warmup_url("not-a-url"), "", "invalid URL returns empty warm-up URL");
    expect_str(ai_build_ollama_warmup_json("llama3.2:1b"),
               "{\"model\":\"llama3.2:1b\",\"prompt\":\"\",\"keep_alive\":\"10m\"}",
               "Ollama warm-up JSON payload");

    // Model discovery URL & response parsing.
    expect_str(ai_models_list_url("https://api.groq.com/openai/v1/chat/completions"),
               "https://api.groq.com/openai/v1/models", "Groq models list URL");
    expect_str(ai_models_list_url("http://localhost:11434/v1/chat/completions"),
               "http://localhost:11434/v1/models", "Ollama models list URL");
    expect_str(ai_models_list_url("https://example.com/custom"), "",
               "non-chat-completions URL returns empty models URL");
    std::vector<std::string> models = ai_parse_models_response(
        "{\"data\":[{\"id\":\"whisper-large-v3\"},{\"id\":\"openai/gpt-oss-20b\"},"
        "{\"id\":\"meta-llama/llama-prompt-guard-2-22m\"},{\"id\":\"openai/gpt-oss-120b\"}]}");
    check(models.size() == 2, "non-chat models filtered out when chat models exist");
    if (models.size() == 2) {
        expect_str(models[0], "openai/gpt-oss-20b", "first chat model kept");
        expect_str(models[1], "openai/gpt-oss-120b", "second chat model kept");
    }

    // Non-streaming JSON response parsing.
    std::string content;
    check(ai_parse_json_response("{\"choices\":[{\"message\":{\"role\":\"assistant\",\"content\":\"Answer!\"}}]}",
                                 content, err),
          "non-streaming completion parsed");
    expect_str(content, "Answer!", "non-streaming content extracted");
    check(err.empty(), "non-streaming completion has no error");

    check(!ai_parse_json_response("{\"error\":{\"message\":\"Rate limit exceeded\"}}", content, err),
          "error JSON returns false");
    expect_str(err, "Rate limit exceeded", "error JSON message extracted");

    // Page context normalization & UTF-8 safe truncation.
    expect_str(ai_truncate_page_context("  Hello   world \r\n\r\n\r\n  next\t\tline  ", 100),
               "Hello world\n\nnext line", "whitespace collapsed nicely");
    std::string utf8_text = "ăîâșț ăîâșț ăîâșț";
    std::string truncated = ai_truncate_page_context(utf8_text, 7);
    check(g_utf8_validate(truncated.c_str(), -1, nullptr), "truncated UTF-8 remains valid");
    check(truncated.find("[Truncated]") != std::string::npos, "truncated text includes marker");

    // Actionable error formatting.
    std::string ollama_err = ai_format_error("ollama", KITE_DEFAULT_AI_ENDPOINT, "llama3.2", 0, "Connection refused");
    check(ollama_err.find("ollama serve") != std::string::npos, "Ollama connection error suggests ollama serve");
    std::string auth_err = ai_format_error("groq", groq.default_endpoint, groq.default_model, 401, "Invalid API key");
    check(auth_err.find("kite://settings") != std::string::npos, "Auth error points to kite://settings");
    std::string model_err = ai_format_error("ollama", KITE_DEFAULT_AI_ENDPOINT, "llama3.2", 404, "");
    check(model_err.find("ollama pull llama3.2") != std::string::npos, "Ollama 404 suggests ollama pull");
    std::string rate_err = ai_format_error("groq", groq.default_endpoint, groq.default_model, 429, "TPM limit", 12);
    check(rate_err.find("12s") != std::string::npos, "HTTP 429 error surfaces Retry-After seconds");

    // Token-budget guard & max_tokens serialization.
    check(ai_provider_token_budget("groq") <= 6000, "Groq budget leaves headroom under 8k TPM");
    check(ai_provider_max_output_tokens("groq") > 0, "Groq sets a max_tokens output cap");
    std::string capped_json = ai_build_chat_request_json("openai/gpt-oss-20b", messages, true, 1536);
    check(capped_json.find("\"max_tokens\":1536") != std::string::npos, "max_tokens serialized when > 0");

    std::vector<AiMessage> huge_chat = {
        {"system", "You are Kite AI."},
        {"system", "Current browser page context:\n" + std::string(12000, 'a')},
        {"user", "Old question 1 " + std::string(1000, 'b')},
        {"assistant", "Old answer 1 " + std::string(1000, 'c')},
        {"user", "Old question 2 " + std::string(1000, 'd')},
        {"assistant", "Old answer 2 " + std::string(1000, 'e')},
        {"user", "Latest question"},
    };
    bool trimmed = false;
    std::vector<AiMessage> bounded = ai_trim_messages_to_budget(huge_chat, 600, &trimmed);
    check(trimmed, "oversized conversation triggers trimming");
    check(!bounded.empty() && bounded.front().role == "system" && bounded.front().content == "You are Kite AI.",
          "primary system prompt preserved");
    check(!bounded.empty() && bounded.back().role == "user" && bounded.back().content == "Latest question",
          "latest user message preserved");
    size_t bounded_tokens = 0;
    for (const auto &m : bounded)
        bounded_tokens += 4 + ai_estimate_tokens(m.content);
    check(bounded_tokens <= 620, "trimmed conversation fits near token budget");

    // AI personas & font-size normalization.
    check(ai_persona_presets().size() >= 5, "at least 5 AI personas available");
    expect_str(ai_normalize_persona(nullptr), "concise", "null persona defaults to concise");
    expect_str(ai_normalize_persona("DEVELOPER"), "developer", "persona normalized case-insensitively");
    expect_str(ai_normalize_persona("invalid"), "concise", "unknown persona defaults to concise");
    check(std::string(ai_persona_preset("tutor").system_prompt).find("Tutor") != std::string::npos,
          "tutor persona has tailored prompt");
    expect_str(ai_normalize_font_size("SMALL"), "small", "small font size normalized");
    expect_str(ai_normalize_font_size("large"), "large", "large font size normalized");
    expect_str(ai_normalize_font_size("giant"), "medium", "unknown font size defaults to medium");

    if (failures) {
        std::fprintf(stderr, "%d AI logic test(s) failed\n", failures);
        return 1;
    }
    return 0;
}
