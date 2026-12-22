#pragma once

#include <webkit2/webkit2.h>

// Creates the WebKit context used by normal tabs. The default profile keeps the
// legacy default context; named profiles get an isolated website data manager.
void app_context_init();

// Applies Kite's cache model and multi-process settings to a WebKit context.
void app_configure_webkit_context(WebKitWebContext *ctx);

WebKitWebContext *app_webkit_context();
