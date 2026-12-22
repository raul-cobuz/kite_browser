#pragma once

#include <webkit2/webkit2.h>

#include <string>

// Registers the kiteAi script message handler on Kite's WebKit user content managers.
void ai_chat_init();

// Registers a kite://ai WebKitWebView and returns a fresh per-page secret token
// used to authenticate script messages from that view.
std::string ai_chat_register_view(WebKitWebView *web_view);

// Records the most recently active non-AI web view so kite://ai tabs can still
// extract context from the page the user was reading.
void ai_chat_note_active_view(WebKitWebView *web_view);

// Opens the AI sidebar and starts summarizing the active web page.
void ai_chat_summarize_active_page();

// Opens the AI sidebar and attaches the active web page as context so the user
// can ask a custom question about it.
void ai_chat_ask_about_active_page();

void ai_chat_selection(const std::string &text, bool summarize);
