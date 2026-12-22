#include "app_context.h"

#include <glib.h>

#include "profile.h"

static WebKitWebContext *context = nullptr;

static void configure_memory_pressure() {
    static bool configured = false;
    if (configured)
        return;
    configured = true;

    // Trigger conservative/strict GC and cache eviction early so long-running
    // sessions stay light, without forcefully killing active tabs (kill = 0).
    WebKitMemoryPressureSettings *mp = webkit_memory_pressure_settings_new();
    webkit_memory_pressure_settings_set_memory_limit(mp, 1024);
    // Set strict threshold before conservative: WebKit defaults strict to 0.5
    // and asserts conservative < strict on each setter call.
    webkit_memory_pressure_settings_set_strict_threshold(mp, 0.75);
    webkit_memory_pressure_settings_set_conservative_threshold(mp, 0.5);
    webkit_memory_pressure_settings_set_kill_threshold(mp, 0.0);
    webkit_memory_pressure_settings_set_poll_interval(mp, 30.0);
    webkit_website_data_manager_set_memory_pressure_settings(mp);
    webkit_memory_pressure_settings_free(mp);
}

void app_configure_webkit_context(WebKitWebContext *ctx) {
    if (!ctx)
        return;
    // WebKitGTK 4.1 already uses isolated secondary web processes per view;
    // optimize the memory/disk cache profile for general web browsing.
    webkit_web_context_set_cache_model(ctx, WEBKIT_CACHE_MODEL_WEB_BROWSER);
}

void app_context_init() {
    if (context)
        return;

    configure_memory_pressure();

    if (profile_is_default()) {
        context = webkit_web_context_get_default();
        app_configure_webkit_context(context);
        return;
    }

    const gchar *data_dir = profile_webkit_data_dir();
    const gchar *cache_dir = profile_webkit_cache_dir();
    WebKitWebsiteDataManager *manager =
        webkit_website_data_manager_new("base-data-directory", data_dir, "base-cache-directory", cache_dir, nullptr);
    if (!manager) {
        g_printerr("[Kite] Could not create the WebKit data manager for profile %s; using the default context.\n",
                   profile_current_id());
        context = webkit_web_context_get_default();
        app_configure_webkit_context(context);
        return;
    }

    context = webkit_web_context_new_with_website_data_manager(manager);
    app_configure_webkit_context(context);
    g_object_unref(manager);
}

WebKitWebContext *app_webkit_context() {
    if (!context)
        app_context_init();
    return context ? context : webkit_web_context_get_default();
}
