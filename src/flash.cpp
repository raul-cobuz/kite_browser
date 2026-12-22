#include "flash.h"

#include "adblock.h"

extern "C" {
extern const char kite_ruffle_license[], kite_ruffle_license_end[];
extern const char kite_ruffle_js[], kite_ruffle_js_end[];
extern const char kite_ruffle_wasm[], kite_ruffle_wasm_end[];
extern const char kite_ruffle_mvp[], kite_ruffle_mvp_end[];
}

namespace {

struct Asset {
    const char *path;
    const char *start;
    const char *end;
    const char *mime;
};

// Expose only the immutable emulator assets. The browser's internal pages
// have their own scheme and never acquire these cross-origin permissions.
void serve_runtime(WebKitURISchemeRequest *request, gpointer) {
    static const Asset assets[] = {
        {"/license", kite_ruffle_license, kite_ruffle_license_end, "text/plain"},
        {"/ruffle.js", kite_ruffle_js, kite_ruffle_js_end, "application/javascript"},
        {"/ruffle_web_bg.QDRSAAAZ.wasm", kite_ruffle_wasm, kite_ruffle_wasm_end, "application/wasm"},
        {"/ruffle_web-wasm_mvp_bg.UMWKJ7EM.wasm", kite_ruffle_mvp, kite_ruffle_mvp_end, "application/wasm"},
    };
    for (const auto &asset : assets) {
        if (g_strcmp0(webkit_uri_scheme_request_get_path(request), asset.path) != 0)
            continue;
        auto length = asset.end - asset.start;
        g_autoptr(GInputStream) stream = g_memory_input_stream_new_from_data(asset.start, length, nullptr);
        g_autoptr(WebKitURISchemeResponse) response = webkit_uri_scheme_response_new(stream, length);
        SoupMessageHeaders *headers = soup_message_headers_new(SOUP_MESSAGE_HEADERS_RESPONSE);
        soup_message_headers_set_content_type(headers, asset.mime, nullptr);
        soup_message_headers_append(headers, "Access-Control-Allow-Origin", "*");
        webkit_uri_scheme_response_set_http_headers(response, headers);
        webkit_uri_scheme_response_set_content_type(response, asset.mime);
        webkit_uri_scheme_request_finish_with_response(request, response);
        return;
    }
    g_autoptr(GError) error = g_error_new_literal(G_IO_ERROR, G_IO_ERROR_NOT_FOUND, "Unknown player asset");
    webkit_uri_scheme_request_finish_error(request, error);
}

} // namespace

void flash_register_runtime(WebKitWebContext *context) {
    auto *security = webkit_web_context_get_security_manager(context);
    webkit_security_manager_register_uri_scheme_as_secure(security, "kite-ruffle");
    webkit_security_manager_register_uri_scheme_as_cors_enabled(security, "kite-ruffle");
    webkit_web_context_register_uri_scheme(context, "kite-ruffle", serve_runtime, nullptr, nullptr);
}

void flash_init_embeds() {
    // Defer loading the emulator until a page contains Flash content.
    static const char script[] = R"JS(
    (() => {
      if (window.RufflePlayer) return;
      const selector = 'object[type="application/x-shockwave-flash" i],embed[type="application/x-shockwave-flash" i],object[data*=".swf" i],embed[src*=".swf" i],object param[name="movie" i]';
      function install() {
        observer.disconnect();
        if (window.RufflePlayer) return;
        const script = document.createElement('script');
        script.src = 'kite-ruffle://runtime/ruffle.js';
        (document.head || document.documentElement).appendChild(script);
      }
      const observer = new MutationObserver(records => {
        for (const record of records) {
          for (const node of record.addedNodes) {
            if (node.nodeType !== 1) continue;
            const tag = node.tagName;
            if (tag === 'OBJECT' || tag === 'EMBED') {
              if (node.matches(selector)) { install(); return; }
            } else if (node.childElementCount &&
                       (node.getElementsByTagName('object').length || node.getElementsByTagName('embed').length) &&
                       node.querySelector(selector)) {
              install();
              return;
            }
          }
        }
      });
      if (document.querySelector(selector)) install();
      else observer.observe(document, {subtree:true, childList:true});
    })();
    )JS";
    const gchar *sites[] = {"http://*/*", "https://*/*", nullptr};
    WebKitUserScript *loader = webkit_user_script_new(script, WEBKIT_USER_CONTENT_INJECT_ALL_FRAMES,
                                                       WEBKIT_USER_SCRIPT_INJECT_AT_DOCUMENT_END, sites, nullptr);
    adblock_add_script_to_all(loader);
    webkit_user_script_unref(loader);
}

const char *flash_player_content() {
    return R"HTML(
<style>
.flash { max-width:1100px; }
#stage { display:grid; place-items:center; background:#0b1220; color:#dce7ff; border-radius:16px;
  min-height:260px; height:min(65vh,680px); overflow:hidden; }
#stage.dragging { outline:3px solid var(--accent); }
#stage ruffle-player { width:100%; height:100%; min-height:0; }
#stage:fullscreen { height:100%; border-radius:0; }
#status { color:var(--muted); overflow-wrap:anywhere; }
.flash button:disabled { opacity:.5; cursor:default; }
</style>
<main id="main-content" tabindex="-1" class="content flash">
<div class="page-header"><h1>Flash games</h1>
<div class="page-actions">
<input type="file" id="file" accept=".swf" hidden>
<button class="btn primary" id="open">Open SWF…</button>
<button class="btn" id="restart" disabled>Restart</button>
<button class="btn" id="fullscreen" disabled>Full screen</button>
</div></div>
<div id="stage"><p>Drop a .swf game here</p></div>
<p role="status" id="status">Powered by Ruffle · Works offline</p>
<a href="kite-ruffle://runtime/license">Ruffle 0.8.0 license</a>
</main>
<script>window.RufflePlayer = {config:{polyfills:false, autoplay:'on', allowScriptAccess:false,
  backgroundExecutionMode:'none', allowNetworking:'none', openUrlMode:'deny'}};</script>
<script src="kite-ruffle://runtime/ruffle.js"></script>
<script>
(() => {
  const stage = document.getElementById('stage');
  const input = document.getElementById('file');
  const status = document.getElementById('status');
  const restart = document.getElementById('restart');
  const fullscreen = document.getElementById('fullscreen');
  let current;
  async function play(file) {
    if (!file) return;
    current = file;
    restart.disabled = fullscreen.disabled = true;
    stage.replaceChildren();
    status.textContent = 'Loading ' + file.name + '…';
    try {
      const data = new Uint8Array(await file.arrayBuffer());
      if (file !== current) return;
      const signature = String.fromCharCode(...data.slice(0,3));
      if (data.length < 8 || !['FWS','CWS','ZWS'].includes(signature))
        throw new Error('Choose a valid SWF file.');
      const player = window.RufflePlayer.newest().createPlayer();
      stage.appendChild(player);
      await player.ruffle().load({data, swfFileName:file.name});
      if (file !== current || !player.isConnected) return;
      status.textContent = file.name + ' · Ruffle';
      restart.disabled = fullscreen.disabled = false;
      player.focus();
    } catch (error) {
      if (file === current) status.textContent = 'Unable to play this file. ' + error.message;
    }
  }
  document.getElementById('open').onclick = () => input.click();
  input.onchange = () => { play(input.files[0]); input.value = ''; };
  restart.onclick = () => play(current);
  fullscreen.onclick = async () => {
    try {
      await stage.requestFullscreen();
    } catch {
      status.textContent = 'Full screen is unavailable in this window.';
    }
  };
  stage.ondragover = event => { event.preventDefault(); stage.classList.add('dragging'); };
  stage.ondragleave = () => stage.classList.remove('dragging');
  stage.ondrop = event => {
    event.preventDefault();
    stage.classList.remove('dragging');
    play(event.dataTransfer.files[0]);
  };
})();
</script>
)HTML";
}
