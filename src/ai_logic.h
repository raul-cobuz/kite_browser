#pragma once

#include <cstddef>
#include <string>
#include <vector>

struct AiProviderPreset {
    const char *id;
    const char *label;
    const char *default_endpoint;
    const char *default_model;
    bool requires_api_key;
    const char *hint;
};

struct AiMessage {
    std::string role;
    std::string content;
};

constexpr const char *KITE_DEFAULT_AI_PROVIDER = "groq";
constexpr const char *KITE_DEFAULT_AI_ENDPOINT = "https://api.groq.com/openai/v1/chat/completions";
constexpr const char *KITE_DEFAULT_AI_MODEL = "openai/gpt-oss-20b";
constexpr size_t KITE_AI_MAX_PAGE_CONTEXT_CHARS = 10000;

// Normalizes a provider string to one of: groq, ollama, openrouter, gemini, custom.
// Unknown or empty values fall back to "groq".
const char *ai_normalize_provider(const char *provider);

// Returns all built-in provider presets in UI display order.
const std::vector<AiProviderPreset> &ai_provider_presets();

// Looks up the preset for a provider id (normalizing unknown ids to "groq").
AiProviderPreset ai_provider_preset(const std::string &provider);

// Serializes an OpenAI-compatible /v1/chat/completions request payload.
// When max_tokens > 0, includes "max_tokens" to bound completion length and TPM usage.
std::string ai_build_chat_request_json(const std::string &model, const std::vector<AiMessage> &messages, bool stream,
                                       int max_tokens = 0);

// Parses a single SSE line (e.g. "data: {...}" or "data: [DONE]").
// Returns true if the line carried an SSE data payload (delta, done, or error).
bool ai_parse_sse_line(const std::string &line, std::string &delta_out, std::string &error_out, bool &done_out);

// Parses a non-streaming OpenAI-compatible JSON response or error payload.
// Returns true if assistant content was extracted; otherwise sets error_out when available.
bool ai_parse_json_response(const std::string &body, std::string &content_out, std::string &error_out);

// Collapses noisy whitespace in extracted page text and truncates safely on a UTF-8 boundary.
std::string ai_truncate_page_context(const std::string &text, size_t max_chars = KITE_AI_MAX_PAGE_CONTEXT_CHARS);

// Formats an actionable, user-facing error message for connection or configuration issues.
std::string ai_format_error(const std::string &provider, const std::string &endpoint, const std::string &model,
                            int http_status, const std::string &raw_error, int retry_after_seconds = 0);

// Derives Ollama's /api/generate warm-up URL from an OpenAI-compatible endpoint
// (e.g. http://localhost:11434/v1/chat/completions -> http://localhost:11434/api/generate).
// Returns empty string if the endpoint cannot be parsed as http/https.
std::string ai_ollama_warmup_url(const std::string &endpoint);

// Builds a zero-token Ollama pre-warm payload to load the model into memory.
std::string ai_build_ollama_warmup_json(const std::string &model);

// Derives the OpenAI-compatible /models URL from a /chat/completions endpoint.
// Returns empty string if the URL is not http/https or does not end with /chat/completions.
std::string ai_models_list_url(const std::string &endpoint);

// Parses an OpenAI-compatible GET /models JSON response and returns chat-capable
// model IDs (filtering out obvious audio/guardrail-only models when chat models exist).
std::vector<std::string> ai_parse_models_response(const std::string &body);

// Conservative token estimator used to stay within free-tier TPM rate limits.
size_t ai_estimate_tokens(const std::string &text);

// Recommended input token budget per provider (e.g. leaves headroom under Groq's 8,000 TPM).
size_t ai_provider_token_budget(const std::string &provider);

// Recommended max_tokens completion cap per provider (0 means omit and let provider decide).
int ai_provider_max_output_tokens(const std::string &provider);

// Trims attached page context and oldest conversation turns to stay within max_input_tokens,
// while preserving the core system prompt and the latest user message.
std::vector<AiMessage> ai_trim_messages_to_budget(const std::vector<AiMessage> &messages, size_t max_input_tokens,
                                                  bool *trimmed_out = nullptr);

struct AiPersonaPreset {
    const char *id;
    const char *label;
    const char *system_prompt;
};

constexpr const char *KITE_DEFAULT_AI_PERSONA = "concise";
constexpr const char *KITE_DEFAULT_AI_FONT_SIZE = "medium";

const std::vector<AiPersonaPreset> &ai_persona_presets();
const char *ai_normalize_persona(const char *persona);
AiPersonaPreset ai_persona_preset(const std::string &persona);
const char *ai_normalize_font_size(const char *font_size);
