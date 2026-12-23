# Kite Browser

A lightweight Linux web browser built with **C++17**, **GTK3**, and **WebKitGTK 4.1**.

Kite is a native GTK3 browser shell around the WebKitGTK web engine. WebKitGTK handles HTML/CSS/JavaScript parsing, layout, rendering, networking, TLS, cookies, media, printing, and snapshots; Kite adds tabs, privacy controls, profiles, sync, extensions, an optional AI assistant, and a bundled Ruffle Flash player.

<!-- Screenshot placeholder: add a current screenshot of the Kite window here when available. -->

## Contents

- [Features](#features)
- [How it works](#how-it-works)
- [Project layout](#project-layout)
- [Build and run](#build-and-run)
- [Usage](#usage)
- [Extensions](#extensions)
- [Data and configuration](#data-and-configuration)
- [Limitations and roadmap](#limitations-and-roadmap)
- [Credits and license](#credits-and-license)

## Features

**Tabs and windows**

- Multiple windows, side-by-side split view, vertical tabs, pinned tabs, collapsible live tab groups, saved tab groups, duplicate tab (`Ctrl+Shift+U`), recently closed tabs, restore closed window (`Ctrl+Shift+N`), visual tab overview (`Ctrl+Shift+A`), and a tab context menu.
- Lazy session restore across windows (including pinned tabs, live groups, and split pairs) and automatic sleeping of inactive background tabs (skips active, pinned, audible, and incognito tabs).
- Incognito tabs sharing one ephemeral session until the last incognito tab closes, plus container tabs with isolated temporary cookie jars.

**Pages and tools**

- Omnibox with URL normalization and local suggestions from history, bookmarks, pinned links, and internal pages; command palette (`Ctrl+K`) for tabs, saved groups, history, bookmarks, and actions; visual tab overview (`Ctrl+Shift+A`); find bar; per-site zoom; DevTools.
- Search engines (Google, DuckDuckGo, Startpage, Brave), custom engines, and `!bang` shortcuts.
- Bookmarks with nested folders and a bookmark bar, bulk actions, duplicate cleanup, HTML import preview/export, direct bookmark/history import from detected Firefox, Chrome, Chromium, Brave, and Edge profiles, SQLite history, reading list with notes and text highlights, and a Reader Mode overlay using site-specific extraction rules with heuristic fallback, highlights, and Markdown/PDF export.
- Customizable `kite://newtab` start page with recent searches, up to five pinned links, recent history/bookmarks, background image, greeting, clock, Open-Meteo weather, compact layout, and up to twelve quick links.
- Persistent SQLite download history (`kite://downloads` / `Ctrl+J` and toolbar popover) with search, pause/resume/retry, missing-file detection, and destination prompts for new downloads; native print dialog and save-page-as-PDF (`Ctrl+Shift+M`); PNG screenshots of the visible area or full page; and friendly network/TLS/crash error pages with the offline **Kite Drift** game.

**Privacy and profiles**

- Ad and tracker blocking through WebKit content blockers, custom filter lists, Standard/Strict tracking protection modes, and in-page YouTube ad handling; global and per-site toggles for ads, JavaScript, images, and dark mode.
- Third-party cookies blocked and ITP enabled; persistent cookies stored in `cookies.sqlite`; tracking parameters stripped from links; HTTPS-only mode (enabled by default) with exact-host HTTP exceptions; `kite://sites` site-data dashboard, clear current-site data, granular clear-on-exit categories, and per-host keep-on-exit whitelists.
- Permission prompts for camera/microphone, location, notifications, clipboard, pointer lock, device info, DRM, XR, and cross-site data, with permission presets (`strict`, `balanced`, `permissive`), optional expiry/session-only persistence, and per-site management.
- Per-profile password manager backed by the desktop Secret Service keyring for HTTPS regular tabs: multiple accounts per origin, CSPRNG password generator, Argon2id + XChaCha20-Poly1305 encrypted import/export, and manual form submission by default.
- Default, named, guest, and per-origin web-app profiles; local folder and WebDAV (`davs://` via GVfs) sync with selective categories (bookmarks, pins, history, settings) and optional passphrase encryption; manual ZIP profile backup/restore (with optional Argon2id + XChaCha20-Poly1305 passphrase encryption, automatic secret scrubbing, and restore preview) plus scheduled encrypted backups configured at `kite://settings`.

**Extras**

- WebExtension-style extension manager with folder, ZIP, and signature-verified local CRX3 installation, content scripts/styles, background pages, options/popups, and a `chrome.*` compatibility subset.
- Optional AI assistant using OpenAI-compatible endpoints (Groq, Ollama, OpenRouter, Gemini, or a custom server), with personas, page context, summarize/ask actions, and saved chats.
- Bundled Ruffle 0.9.0-nightly.2026.12.23 Flash player at `kite://flash` and automatic SWF embed detection on web pages.
- Light, dark, and system themes; accent colors; comfortable/compact density; configurable toolbar buttons; ATK accessibility metadata, focus cues, skip links, and reduced-motion CSS.
- gettext localization with German, Spanish, French and partial Italian and Romanian catalogs, plus update checks for source, Debian, AppImage, and Flatpak installs.

## How it works

Kite does **not** implement its own web engine, HTML/CSS/JS parser, layout engine, or network stack. Those responsibilities belong to WebKitGTK 4.1 (with JavaScriptCoreGTK 4.1). Kite is the browser shell and the supporting logic around it:

- **`kite_core`** — a static, UI-independent library containing testable logic: settings, session, SQLite history/bookmarks/reading/downloads/AI chats, profile registry, desktop keyring secret storage and log redaction, multi-account password manager/generator, external browser importer, sync and encryption, backup/restore, bookmark HTML, Reader Mode site rules, URL normalization, omnibox suggestions, AI request/provider logic, extension DNR translation and ZIP extraction, ad-block rule helpers, theme generation, localization, updater version logic, tab-sleep logic, and internal-link action guards.
- **`mybrowser`** (and debug `mybrowser-debug`) — the GTK3 application built from `src/main.cpp` and the UI modules. It uses WebKit2GTK 4.1, GTK3, libsecret, and the `kite_core` library. WebKit handles page loading and rendering; Kite supplies WebKit contexts, URI schemes, policies, injected scripts/styles, and native GTK dialogs.
- **Isolation** — regular tabs use the profile's WebKit context (the default context for the default profile, an isolated website-data manager for other profiles). Incognito and container tabs use ephemeral contexts; container pop-ups share their opener's temporary jar. Profiles separate settings, history, extensions, cookies, and WebKit data.
- **URI schemes** — `kite://` serves Kite's internal pages, `kite-ext://<id>/...` serves extension pages/assets, and `kite-ruffle://` serves the embedded Ruffle runtime. Internal pages that mutate state require a per-run action token generated at startup, so web pages cannot forge them.
- **Startup order** — parse CLI flags, initialize the selected profile, load settings and SQLite history, optionally run encrypted/plain folder sync, initialize WebKit contexts/schemes/extensions, then restore the session and open windows. Shutdown saves the session/settings and clears cookies/site data if clear-on-exit is enabled.

## Project layout

```
src/main.cpp                  CLI handling, startup, shutdown, CLI update check
src/browser_window.*          windows, toolbar, tools menu, shortcuts, gestures, web apps
src/tabs.*                    tab lifecycle, pinned/vertical/grouped tabs, containers, sleep
src/collections.*             live tab groups, bookmark bar/folders
src/kite_pages.*              kite:// internal pages and settings/profiles/sync/extensions UI
src/command_palette.*         Ctrl+K palette and saved tab groups
src/history.*, session.*, settings.*, profile.*, secrets.*
                              SQLite store, session.ini, settings.ini, profiles, keyring secrets & log redaction
src/sync.*, sync_crypto.*, backup.*, backup_schedule.*, backup_scheduler.*, privacy_tools.*
                              folder/WebDAV sync & encryption, backup/restore, scheduled encrypted backups, sync/archive dialogs
src/privacy.*, permissions.*, tracking_protection.*, browser_importer.*
                              privacy popover/site-data tools, permission prompts, tracking protection, browser importer
src/adblock.*, adblock_rules.*, youtube_adblock.*
                              content blockers, custom filter lists, exceptions, YouTube handling
update_filters.py             generates filters.json (repository root)
src/extensions.*, extension_dnr.*, extension_zip.*
                              extension runtime/chrome bridge, DNR translation, CRX3 verification & ZIP install
src/ai_chat.*, ai_logic.*     AI sidebar/page UI and provider/request logic
src/page_tools.*, reader_rules.*, passwords.cpp, password_manager.*, dark_mode.*, find_bar.*
                              screenshots/print/Reader/highlights, Reader rules, form fill & vault/generator, dark mode, find
src/flash.*, offline_game.h   embedded Ruffle runtime, Flash embed detection, offline game
src/errors.*, downloads.*, app_context.*, url_utils.*, omnibox.*, suggestions.*
                              error pages, downloads, WebKit contexts, URL/search/suggestions
src/i18n.*, theme_logic.*, updater_logic.*, tab_sleep_logic.*, bridge_logic.*, bookmark_html.*
                              localization, themes, updater, tab sleep, action guards, bookmark HTML
data/, po/, packaging/, third_party/ruffle/
scripts/                      generate_browser_data.py, check_translations.py, sign_release.py
tests/                        22 C++ test targets plus test_filters.py
```

## Build and run

### Dependencies (Ubuntu / Debian)

```bash
sudo apt install build-essential cmake gettext pkg-config libgtk-3-dev libsecret-1-dev \
  libsodium-dev libarchive-dev libssl-dev libwebkit2gtk-4.1-dev libjavascriptcoregtk-4.1-dev \
  libsqlite3-dev libxml2-dev python3
```

Optional packaging tools: `dpkg-deb` (Debian package), `appimagetool` (AppImage), and `flatpak-builder`/`flatpak` (Flatpak). The project is tested on Ubuntu 24.04 in CI.

### Build, run, and test

```bash
make             # Release build -> ./mybrowser
make debug       # Debug build -> ./mybrowser-debug
make run         # build, regenerate filters.json, and run ./mybrowser
make test        # build and run CTest tests (22 C++ tests + adblock_filters)
make filters     # regenerate filters.json from update_filters.py
make locales     # compile po/*.po gettext catalogs
```

A direct CMake build works too (binaries are written to the repository root):

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build
ctest --test-dir build --output-on-failure
```

`filters.json` is generated by `python3 update_filters.py` and is looked up next to the executable, in `../share/kite` relative to it, in the current working directory, in the profile config directory, or in `/usr/share/kite`.

### Install and desktop integration

```bash
make install
```

By default this installs `~/.local/bin/kite`, `filters.json` (in `BINDIR` and `share/kite`), compiled locales under `share/locale`, the desktop entry, and icons; if `~/Desktop` exists it also creates a desktop shortcut. Override `PREFIX`, `BINDIR`, `DATADIR`, or `DESTDIR` as needed. Restart a running Kite instance to pick up a new binary.

```bash
make default-browser   # xdg-settings set default-web-browser kite.desktop
```

Some desktops ask for confirmation or only allow changing the default browser in their own settings. The same action is available from `kite://settings`.

### Packages and CI

```bash
make package-deb       # -> dist/kite-browser_<version>_<arch>.deb
make package-appimage  # -> dist/Kite-<version>-<arch>.AppImage (+ zsync update info)
make package-flatpak   # -> dist/Kite-<version>.flatpak (Flatpak ID io.github.kitebrowser.Kite)
```

CI (`.github/workflows/build.yml`) runs `python3 scripts/check_translations.py`, `make`, `make debug`, `make test`, and `make filters` on Ubuntu 24.04. The release workflow (`.github/workflows/release.yml`) builds Debian, AppImage, and Flatpak artifacts for `v*` tags and manual runs; `v*` tags publish a GitHub release with all packages and `SHA256SUMS`, while manual runs keep them as workflow artifacts.

Tag publishing requires the repository secret `KITE_SIGNING_SEED` (64 hex characters encoding the Ed25519 seed corresponding to the public key in `src/updater_logic.h`). Kite signs each package and the checksum manifest with detached `.ed25519` signatures. The release job stops if the keys mismatch. Set `SOURCE_DATE_EPOCH` before compiling to normalize build paths and timestamps. CI uses the commit time and compares repeated Debian packages. AppImage CI checks tool and runtime hashes. Refresh those pins when upgrading either input. For local builds install `libgdk-pixbuf2.0-bin` and set `APPIMAGETOOL` and `APPIMAGE_RUNTIME` to the matching executables.

Run `python3 scripts/check_translations.py` with gettext installed to check catalogs against the tracked template. The GTK HighContrast theme enables system colors and stronger focus outlines on internal pages. Use F6 and Shift+F6 to cycle between browser controls and content.

## Usage

### Command-line flags

| Flag / argument | Effect |
|---|---|
| `kite [url\|query]` | Open a URL, search query, or `kite://` page in a new window. |
| `--url=<url>` / `--url <url>` | Open a specific URL or query. |
| `--profile=<id>` / `--profile <id>` | Start in a named profile (falls back to the default if unknown). |
| `--guest` | Use a throwaway profile whose temporary directory is removed on exit. |
| `--app=<url>` | Open an HTTP(S) URL in web-app mode with a persistent per-origin profile. Credentials in the URL are rejected. |
| `--version` | Print the Kite version. |
| `--check-update` | Query the configured GitHub release endpoint and print available update/download details. |

### Internal pages

Type any of these in the address bar:

| Page | Purpose |
|---|---|
| `kite://newtab` | Start page with search, recent searches, pinned links, quick links, history/bookmarks. |
| `kite://history` | Browse, search, deduplicate, bulk-delete, or clear history. |
| `kite://bookmarks` | Nested bookmark folders, search, bulk move/delete, deduplication, HTML import preview/export. |
| `kite://downloads` | Persistent download history with search, open/open folder, pause/resume/retry, missing-file detection, and clear finished. |
| `kite://reading` | Reading list with notes and highlights. |
| `kite://extensions` | Install, enable/disable, reload, configure, or remove extensions. |
| `kite://profiles` | Create, rename, delete, or switch profiles; open guest mode. |
| `kite://sync` | Choose a local or WebDAV (`davs://`) sync folder, select categories, run sync or export, and manage encryption. |
| `kite://sites` | Site data & privacy dashboard for cookies, storage/cache, permissions, zoom, content exceptions, keep-on-exit whitelist, and time-range or per-site clearing. |
| `kite://settings` | Appearance/theme, search, start page, performance, AI, privacy/filter lists/permissions/clear-on-exit, scheduled encrypted backups, browser import, and password manager access. |
| `kite://welcome` | Feature tour, shortcuts overview, one-click browser import, and initial theme/search/privacy setup. |
| `kite://ai` | Full-page AI chat; the sidebar uses the same page. |
| `kite://diagnostics` | Kite, GTK, WebKit and Ruffle versions, language, installation type and update instructions. |
| `kite://flash` | Local SWF player backed by Ruffle. |

Unknown `kite://` hosts show a 404 page. Mutating action URLs require a per-run token; pages opened from untrusted sources without it fall back to the read-only page.

### Shortcuts and gestures

Open **Tools → Shortcuts and gestures…** to remap or disable shortcuts (fields accept GTK accelerators such as `<Ctrl>t` or `F8`; separate alternatives with `;`; clear a field to disable it) and to change Shift + left-drag actions.

| Shortcut | Action |
|---|---|
| `Ctrl+T` | New tab |
| `Ctrl+N` | New window |
| `Ctrl+Shift+U` | Duplicate current tab |
| `Ctrl+Shift+P` | New incognito tab |
| `Ctrl+W` | Close tab |
| `Ctrl+Shift+T` | Reopen most recently closed tab |
| `Ctrl+Shift+N` | Reopen last closed window |
| `Ctrl+Tab` / `Ctrl+Shift+Tab` | Next / previous tab |
| `Ctrl+Q` | Quit all windows (saves session) |
| `Ctrl+L` | Focus address bar |
| `Ctrl+K` | Command palette (tabs, history, bookmarks, actions, saved groups) |
| `Ctrl+Shift+A` | Visual tab overview |
| `Ctrl+H` | Open history |
| `Ctrl+Shift+O` | Open bookmarks |
| `Ctrl+J` | Open downloads (`kite://downloads`) |
| `Ctrl+Shift+M` | Save current page as PDF |
| `Ctrl+D` | Bookmark / unbookmark current page |
| `Ctrl+Alt+B` | Toggle bookmark bar |
| `Ctrl+Alt+R` | Save page to reading list or edit notes; include selected text as a highlight |
| `F8` | Toggle Reader Mode |
| `F9` / `Ctrl+Shift+D` | Toggle dark mode |
| `Ctrl+\` | Toggle side-by-side split view |
| `Ctrl+Shift+B` | Toggle vertical tab strip |
| `Ctrl+Shift+L` | Toggle AI sidebar |
| `Ctrl+P` | Print current page |
| `Ctrl+Shift+S` | Save screenshot of visible area (PNG) |
| `Ctrl+Shift+E` | Save full-page screenshot (PNG) |
| `Ctrl+F` / `Ctrl+Shift+F` | Find in page |
| `Ctrl+R` / `Ctrl+Shift+R` | Reload |
| `Alt+Left` / `Alt+Right` | Back / forward |
| `Ctrl++` / `Ctrl+-` / `Ctrl+0` | Zoom in / out / reset (saved per site) |
| `F12` / `Ctrl+Shift+I` | Web Inspector / DevTools |

Additional keyboard behavior: `F6` / `Shift+F6` cycles focus between the toolbar, browser panes, and AI sidebar; `Esc` closes the find bar or returns from the address bar to the page; the reload button stops loading while a page is in progress. Shift + left-drag defaults: left = Back, right = Forward, up = New tab, down = Reload.

### Search, bangs, and the start page

The address bar resolves `localhost` and IP addresses as `http://`, domains containing a dot as `https://`, existing absolute/`~` paths as `file://`, known schemes as-is, and everything else as a search using the selected engine. Default engines are Google, DuckDuckGo, Startpage, and Brave. Built-in bangs are `!yt` (YouTube), `!gh` (GitHub), `!w` (Wikipedia), and `!r` (Reddit), for example `!w WebKitGTK` or `!gh kite browser`. Google `/sorry/` verification pages can optionally fall back to DuckDuckGo.

Close Kite before editing the profile's `settings.ini`, then restart to load custom templates. Each template must be an HTTP(S) URL with exactly one `%s` after the hostname; names are lowercase letters, digits, `_`, or `-`. An empty bang value disables that bang.

```ini
[engines]
docs=https://developer.mozilla.org/en-US/search?q=%s

[bangs]
mdn=https://developer.mozilla.org/en-US/search?q=%s
yt=
```

The start page (`kite://newtab`) supports up to five pinned links (managed from the page itself), recent history/bookmarks, and separate quick links (up to twelve) plus background image, overlay opacity/blur, greeting, clock, and Open-Meteo weather configured at `kite://settings`.

### Web apps, AI, and Flash

- **Web apps** — `kite --app=https://example.com` opens a dedicated per-origin persistent profile (`app-<hash>`), hiding the toolbar/tab strip for a single same-origin tab; `Ctrl+L` reveals the toolbar. **Tools → Install as web app** creates an applications-menu launcher for the current HTTP(S) page in a regular, non-guest tab.
- **AI assistant** — Configure the provider, endpoint, model, and API key at `kite://settings` (keys are stored in the desktop keyring, with session-memory fallback if unavailable). Presets: Groq (default, `openai/gpt-oss-20b`; also reads `GROQ_API_KEY`), Ollama (local, `llama3.2`, no key), OpenRouter, Google Gemini, and any custom OpenAI-compatible `/v1/chat/completions` endpoint. Pick a persona (Concise, Developer, Tutor, Translator, Writer) and chat at `kite://ai` or in the sidebar (`Ctrl+Shift+L`); selection/context actions and palette commands can summarize or ask AI about a selection or the current page. Use Find models to query the configured OpenAI-compatible models endpoint (including Ollama), choose a prompt template, search saved titles and messages, or export the active conversation to JSON. Sending attached page or selection text opens a preview, including on retries. Chats are saved in SQLite for regular tabs and not saved in incognito.
- **Flash** — `kite://flash` opens an offline player; choose **Open SWF…** or drop a local `.swf` file. Local games run offline, pause in background tabs, and have network/script access disabled; use standalone SWFs with embedded assets. Embedded playback requires consent per top-level origin. Private tabs use one-time decisions. Reset remembered permissions in the Flash player. The vendored nightly includes an LTR fallback for invalid WebKit language tags. Kite also detects Flash `<object>`/`<embed>` tags on pages, subject to site CSP, asset availability, and Ruffle compatibility.
- **Passwords and reading list** — Press `Ctrl+Alt+R` (or Tools → Save to reading list) to save an article, add notes, and include a selected quote as a highlight; quotes are re-highlighted when revisiting the URL. Use **Tools → Site login (Fill / Save)…** on a regular HTTPS login page to save credentials, generate and fill a new password, or choose among multiple saved accounts for that origin (form submission stays manual by default). Legacy single-login entries are migrated automatically into the per-profile keyring vault. Open **Tools → Password Manager…** (or from `kite://settings` / command palette) to search, edit, or delete logins, generate passwords (8–128 chars via libsodium CSPRNG), and export or import Argon2id + XChaCha20-Poly1305 encrypted `.kitepw` files.
- **Containers, HTTPS-only, profiles, sync, and backup** — Create a container tab from Tools or the command palette for a temporary isolated cookie jar (pop-ups share it; closing the tab and its pop-ups discards it; container tabs are private and excluded from history/session restore). Privacy popover → **HTTPS-only mode** (enabled by default) upgrades HTTP GET navigations and blocks insecure form posts/downgrade redirects, with exact-host exceptions. Profiles are managed at `kite://profiles`. At `kite://sync` select bookmarks, pins, history and settings independently. Excluded categories retain the remote copy and its deletion records. Enter a local path or an existing WebDAV folder such as `davs://cloud.example/remote.php/dav/files/user/Kite` for Nextcloud. Desktop GVfs handles authentication (install `gvfs-backends` on Debian). Sync merges bookmarks, pinned links, history (with deletion tracking), and optional settings into `kite-sync.json`; **Export only** overwrites the folder copy with local data instead of merging, conflict review lets you choose incoming titles/deletions/settings, and **Encrypt and sync** encrypts the same file using Argon2id + XChaCha20-Poly1305 (passphrase required each sync, including startup; cookies, passwords, and extensions stay local). **Tools → Back up profile…** optionally encrypts the archive with a passphrase (Argon2id + XChaCha20-Poly1305) or writes an unencrypted ZIP containing `manifest.json`, a SQLite snapshot, settings, session, saved tab groups, profile filters, extensions, and extension storage; cookies, WebKit caches, keyring logins, and API keys/tokens/passwords in INI files are excluded/scrubbed automatically. **Restore profile…** decrypts if needed and shows a preview (format, file/byte totals, bookmark/history/extension counts, included files, and entry list) before importing a trusted archive into a new profile. Limits: 512 MiB per file, 2 GiB total, 100,000 files. For automatic backups, configure **Scheduled backups** at `kite://settings` (disabled by default): choose a destination folder outside the profile's config/data/cache directories, frequency (Daily or Weekly), and retention count (1–100, default 7). Scheduled backups run in the background while Kite is open and catch up once on next launch if missed (there is no external background daemon), require a passphrase stored in the desktop Secret Service keyring (never falling back to plaintext), write non-overwriting `kite-backup-<profile-id>-YYYYMMDD-HHMMSS.kitebackup` encrypted archives, and prune only older scheduled backups belonging to the same profile after a successful run. You still need the passphrase to restore a scheduled backup on another machine.

## Extensions

Open `kite://extensions` (or the toolbar Extensions button) to **Install from folder** or **Install ZIP / CRX3**, enable/disable, reload all, open an extension's options page/popup, or remove it. A folder must contain `manifest.json`; installed copies live in the profile's `<data dir>/extensions/<id>/`. ZIP installation rejects path traversal, symlinks/hardlinks, and oversized archives (2,000 entries / 50 MB uncompressed limit) and supports a single wrapper directory around `manifest.json`.

Supported manifest features include:

- `content_scripts` with `matches`, `js`, `css`, `run_at`, and `all_frames`.
- `background` with `scripts`, `page`, or `service_worker` (classic dedicated worker with an offscreen WebKit bridge).
- `permissions`, `host_permissions`, `options_ui`/`options_page`, `action`/`browser_action`/`page_action` (title, popup, icon), `icons`, `commands`, and `declarative_net_request.rule_resources`.
- `chrome.storage` (`local` and `sync` share a 5 MB local store per extension), `chrome.runtime` (`id`, `getURL`, `getManifest`, `sendMessage`/`onMessage`, `onInstalled`, `onStartup`, `openOptionsPage`), `chrome.tabs` (`query`, `get`, `create`, `update`, `remove`, `sendMessage`), `chrome.notifications.create`, `chrome.permissions` (checks declared permissions; `remove` returns false), `chrome.commands`, `chrome.action`/`chrome.browserAction` (title, badge text, popup), and a `chrome.declarativeNetRequest` subset. APIs requiring a manifest permission enforce it.
- Extension pages and resources are served through `kite-ext://<id>/...`; `declarativeNetRequest` static and dynamic rules are translated into WebKit content blockers (`block`, `allow`, `upgradeScheme`, and cookie-removal `modifyHeaders`; arbitrary header modification is unsupported).

Example manifest:

```json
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
}
```

### Installing, updating and reviewing access

Kite checks manifest version 2 or 3, name, numeric version, content matches and referenced scripts, styles, pages and ruleset files. The install dialog lists requested permissions and sites.

- **Verified CRX3 packages (`.crx`):** Parsed and cryptographically verified using OpenSSL (`libcrypto`) before any payload files are extracted. Kite verifies the `Cr24` version 3 header, protobuf `CrxFileHeader` / `SignedData` / `AsymmetricKeyProof` fields, and RSA-SHA256 / ECDSA-SHA256 signatures over the exact `"CRX3 SignedData\0"` payload, requiring a valid proof matching the signed 16-byte `crx_id`. Verified CRX3 packages derive their 32-character extension ID (`a`–`p`) directly from `crx_id`. Updates signed by the same publisher key resolve to the same ID and update cleanly through the review flow, keeping stored data and access settings.
- **Unsigned local packages (folders and `.zip`):** Remain unsigned local packages with IDs derived from the sanitized folder or archive name, and the install dialog explicitly warns that publisher signatures are not verified. An unsigned folder or ZIP cannot silently replace an existing verified CRX3 extension: headless installs reject the replacement, and interactive installs show a warning and require explicit second confirmation.
- **Review and reload:** Always review the package ID and trust status before accepting an update because replacements inherit local data and access settings. Kite stages files before swapping directories. **Reload all** reads installed copies.

Open **Access and diagnostics** for an extension to toggle private access or withhold individual declared patterns. Private access includes incognito and container tabs, with a shared extension background and store. Pattern switches control automatic content scripts/styles and scripting host grants. Overlapping grants, tab metadata permissions and network filters apply independently. Reload affected pages to discard previously injected code. Access changes reload the extension runtime. The diagnostics section shows recent worker output, starts, idle shutdowns, translated rule counts and active filter status. Refresh the manager to see new entries.

### Chrome API compatibility

| Area | Kite behavior |
| --- | --- |
| Background | Classic `service_worker` scripts run in a dedicated Web Worker. Events restart the worker after 30 seconds of inactivity. Register listeners at top level. Bundle dependencies in one file. Module workers, service-worker fetch interception and Chrome lifetime guarantees are unavailable. Legacy pages and scripts stay loaded. |
| Alarms and storage | `alarms.create/get/getAll/clear/clearAll`, `onAlarm`, and 5 MB in-memory `storage.session` survive worker idle shutdown. Reloading all extensions or quitting clears alarms, menus and session storage. |
| Tab and navigation events | Background listeners receive `tabs.onCreated/onActivated/onUpdated/onRemoved` and top-frame `webNavigation.onBeforeNavigate/onCommitted/onCompleted` with the respective permissions. Navigation updates cover load state. Window IDs use Kite’s existing single logical window. |
| Menus and notifications | `contextMenus.create/remove/removeAll` with flat page items and `onClicked`. Notifications with up to two buttons use a GTK dialog and `onButtonClicked`. |
| Scripting | `scripting.executeScript` accepts packaged files or a function with JSON arguments and synchronous results. Requires scripting permission and a granted HTTP(S) host. Targets the isolated top frame. |
| Localization and management | `i18n.getUILanguage/getMessage` uses the UI language and default locale catalog. `management.getSelf` and permission-gated `getAll` return basic read-only metadata. Permissions are reviewed during installation and update. Runtime optional grants are unavailable. |

### Declarative Net Request matrix

| Chrome rule or condition | WebKit behavior |
| --- | --- |
| Static and dynamic rules | Merged in ascending priority. Equal-priority allow rules run last. |
| `block`, `allow` | Block or ignore previous matching rules in the filter. |
| `upgradeScheme`, HTTPS-only `redirect.transform.scheme` | WebKit `make-https`. Arbitrary redirects are skipped. |
| `modifyHeaders` | Cookie removal maps to `block-cookies`. Other header edits are unsupported. |
| URL and resource conditions | URL filters, WebKit-compatible regex, case sensitivity, resource inclusions/exclusions, first/third-party and initiator domains. Main frames and subframes share the document type. |
| `requestDomains` | One domain including subdomains, without another URL filter. Unsupported condition keys, including request methods, cause the rule to be skipped. |

Kite lacks Chrome Web Store installation and `webRequest`. Content scripts exclude `kite://` pages. `<all_urls>` covers HTTP and HTTPS. Local files require an explicit `file://` content match.

## Data and configuration

The default profile keeps the legacy paths; named profiles use subdirectories under each root:

| Purpose | Default profile | Named profile |
|---|---|---|
| Config | `~/.config/kite/` | `~/.config/kite/profiles/<id>/` |
| Data | `~/.local/share/kite/` | `~/.local/share/kite/profiles/<id>/` |
| Cache | `~/.cache/kite/` | `~/.cache/kite/profiles/<id>/` |

- `settings.ini` stores settings managed by `kite://settings` plus permission memory, per-site zoom/content/dark-mode exceptions, toolbar visibility, shortcuts/gestures, search templates, local-only `[backup]` schedule settings, and non-secret AI settings. AI API keys and the scheduled-backup passphrase are stored in the desktop Secret Service keyring (`org.kite.Browser.Secret`, with automatic migration from legacy plaintext AI `settings.ini` keys and a session-memory fallback for AI keys when the keyring is unavailable; scheduled backups refuse to run without the keyring); active secrets are redacted from logs. Edit `settings.ini` only while Kite is closed.
- `session.ini` (mode `0600`) stores the window/tab session and pinned/group/split state; `session.dirty` marks an open session for crash recovery; `tab-groups.ini` stores saved tab groups.
- `kite.db` (mode `0600`, SQLite) stores history, bookmarks and bookmark folders, pinned links, reading list notes/highlights, download history, AI chats, and sync deletion tombstones.
- `cookies.sqlite` stores persistent cookies; `webkit/` holds WebKit website data and cache. Non-default profiles use isolated WebKit contexts.
- `profiles.ini` and `active-profile` live in `~/.config/kite/`. Guest mode uses a temporary directory removed at exit. Web-app profiles use IDs of the form `app-<sha256(origin)>`.
- Extensions are installed under `<profile data>/extensions/<id>/`; extension storage and DNR state live in `<profile data>/extension-storage/`.
- `filters.json` is read from the executable directory, `<exe dir>/../share/kite/`, the working directory, the profile config directory (plus the legacy `~/.config/kite/filters.json` for named profiles), or `/usr/share/kite/filters.json`.

Useful environment variables: `KITE_LOCALE_DIR` overrides the compiled gettext locale directory (searched otherwise as `<exe dir>/locale`, `<exe dir>/../share/locale`, `./build/release/locale`, `/usr/share/locale`); `KITE_UPDATE_URL` overrides the release-check API URL. The updater compares against GitHub releases (currently configured for the Kite Browser project), detects Source/Deb/AppImage/Flatpak install kinds, and offers verified package downloads and format-specific installation guidance.

## Limitations and roadmap

Known limitations:

- **Platform/engine:** Linux with GTK3 and WebKitGTK 4.1 only. Site compatibility, media codecs/DRM, and rendering behavior depend on the installed WebKitGTK/GStreamer stack.
- **Extensions:** compatibility subset described above; no Chrome Web Store integration, no `webRequest`, no full service-worker lifecycle, and partial DNR support.
- **Sync:** local folders and WebDAV (`davs://` via desktop GVfs) are supported with independent selection of bookmarks, pins, history, and selected settings; reading list, AI chats, downloads, cookies, passwords, extensions, and extension storage stay local. Encrypted sync requires the passphrase on every sync; older clients cannot read an encrypted `kite-sync.json` and should use another folder.
- **Backups:** manual backups support optional Argon2id + XChaCha20-Poly1305 passphrase encryption or unencrypted ZIP output, while scheduled backups (configured at `kite://settings`) require a desktop keyring passphrase and always encrypt; scheduled backups only run while Kite is open (catching up once on next launch, with no background daemon) and still require the passphrase when restoring on another machine. WebKit cookies/caches, keyring logins, and API keys/tokens/passwords in INI files are excluded/scrubbed, though unencrypted manual backups still contain local browsing data and extensions. Inspect the restore preview and restore only trusted archives.
- **Passwords:** multiple accounts per profile and origin are stored in the desktop Secret Service keyring (falling back to session memory if unavailable); HTTPS regular top-level frames only (embedded frames skipped); filling keeps form submission manual by default; and logins do not sync automatically (use encrypted `.kitepw` import/export instead).
- **AI:** requires a configured external API key (or `GROQ_API_KEY` for Groq) or a local OpenAI-compatible server; requests go directly to the configured endpoint, page context is truncated before sending, and API keys entered in settings are stored in the desktop keyring (with automatic migration from legacy `settings.ini` entries and session-memory fallback when the keyring is unavailable). Incognito chats are not saved.
- **Flash:** depends on Ruffle 0.9.0-nightly.2026.12.23 compatibility, standalone SWF assets, and site CSP/server availability; local `kite://flash` games run with network and script access disabled.
- **Reader Mode:** combines site-specific extraction rules for common sites with a heuristic in-page fallback rather than a full readability engine; some pages may extract imperfectly.
- **Localization/updater:** German, Spanish, French and partial Italian and Romanian catalogs are included with English as fallback; update checks report availability but do not self-update.
- **Incognito:** per-site JavaScript/image controls, permission memory, zoom, reading list, and history are not saved from incognito tabs; extension access requires opt-in per extension and includes private container tabs.

There is no formal release roadmap. Likely areas for future work (not commitments) include broader extension API/DNR coverage, more translations, expanded sync/backup options, additional packaging and desktop-integration polish, and further WebKitGTK compatibility work.

## Credits and license

Kite Browser is MIT-licensed software. Copyright (c) 2026 Raul Cobuz; see [LICENSE](LICENSE).

Built with and grateful to the open-source projects it depends on:

- **WebKitGTK 4.1 / JavaScriptCoreGTK 4.1** — web engine, networking, rendering, content blockers, snapshots, printing, and DevTools.
- **GTK3, GLib/GIO, libsoup 3, Cairo** — native Linux UI and supporting infrastructure.
- **libsecret** — desktop Secret Service keyring integration for saved logins and AI API keys.
- **libsodium** — Argon2id password hashing, XChaCha20-Poly1305 authenticated encryption (sync, profile backups, password export/import), CSPRNG password generation, and secure memory zeroing.
- **libarchive** — extension ZIP extraction and profile backup/restore archives.
- **OpenSSL (`libcrypto`)** — RSA-SHA256 and ECDSA-SHA256 signature verification for local CRX3 extension packages.
- **Python 3, SQLite, libxml2, gettext** — build-time data/filter generation and tests, local storage, bookmark HTML processing, and localization.
- **Ruffle 0.9.0-nightly.2026.12.23** (`@ruffle-rs/ruffle`, MIT OR Apache-2.0) — bundled Flash/SWF emulator in `third_party/ruffle/`; see the license files there.

Thank you to the WebKitGTK, GTK, GNOME, and Ruffle communities.
