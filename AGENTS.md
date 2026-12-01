# DearSQL app — guide for agents and reviewers

The C++20 source of DearSQL, a native SQL client on Dear ImGui (macOS, Windows, Linux, iPad/iPhone, Android). The full architecture guide lives in the parent repository's `AGENTS.md`; this file is what a reviewer of a pull request here needs.

## Layout

- `include/`, `src/`: the app. `src/database/` hosts library connections (tunnels, async loaders, pools, UI state); `src/ui/` is the ImGui UI; `src/cli/` the terminal modes (`--tui`, `--mcp`, `--lsp`).
- `external/libdearsql`: all SQL and driver calls (own repo). `external/imshell`: the ImGui toolkit and platform shell (own repo). `external/acp-cpp`: the agent protocol SDK.
- `tests/database` (GoogleTest, `database_tests`), `tests/ui` (ImGui test engine, `ui_tests`, also the docs screenshots), `sql_format_tests` for pure code.

## Invariants

- **Database work belongs in libdearsql.** Work on the user's databases (their connections) goes through the library: an app backend file growing SQL strings or driver calls is wrong; the app only hosts library calls (`libCall()` around them on loader threads). The app's own storage is not database work: `AppState` (`connections.db`) and `SessionStore` (`session.db`) use sqlite3 directly.
- **The UI thread never blocks on the network or the disk in a way that scales.** Queries, catalog loads, DDL and connects run on `AsyncOperation` workers and are polled with `check()` each frame. The UI thread never destroys a node or connection itself: retired ones go to the reaper.
- **Tabs hold raw pointers into nodes.** Anything that can destroy a node (refresh, drop, workspace switch, quit) closes or rebinds the tabs on it first. Workers never capture a tab; they hold `keepOwnerAlive(node)` or `keepAlive()`.
- **Stable ImGui IDs.** Tree nodes, tabs and popups keep the same ID across frames (`###` suffixes); a changing ID collapses nodes and loses state.
- **Theme, not colours.** Draw with the theme's roles (`getCurrentColors()`) and `Theme::Spacing::*`; menus open through `imshell::BeginMenuPopup` / `BeginContextMenu` / `BeginSelect`.
- **Session restore** (`utils/session_store.hpp`, `TabManager::syncSession`): `syncSession()` runs every frame, so it may only compare integers (keys and revisions); text is copied only when a tab's `draftRevision()` moved, and every write happens on the store's thread. A tab that should come back implements `sessionState()` with plain data (never a pointer) and calls `touchSession()` whenever that would change. Restoring builds no editor and opens no connection: tabs come back as `RestoredTab` placeholders and open on first show. Closing tabs for a quit or workspace switch goes through `suspendSession()` first, or the session reads as the user closing them.
- **Credentials** are encrypted at rest (so is unsaved editor text in `session.db`, which can hold them); never log, print or store them in plain text, and never commit secrets (`SECRETS`, provisioning profiles, keystores).
- **Mobile**: code that cannot run on iOS/Android (subprocesses, terminal modes, updater) sits behind `DEARSQL_MOBILE`.

## Conventions

- Comments: short, lower case, only the why.
- No Python for scripts or edits; shell utilities and the editor.
- New source files are added to `CMakeLists.txt` (`APP_SOURCES`, shared by iOS and Android) or `cmake/Tests.cmake`.
- A user-visible change also updates the website (separate repo): the docs page under `src/pages/docs/`, and the changelog in `src/data/releases.ts`.
- Commit messages: one short subject line.

## Review guidelines

Flag as blocking:

- Work on the UI thread that waits on the network or on the user's data (a query, a connect, reading a user's file, an fsync), or new per-frame work that is more than a few integer compares. Reading the app's own small local stores (settings, `session.db`) once at launch or on a workspace switch is fine.
- A raw pointer (node, tab, connection) that can outlive its owner, or a worker lambda capturing `this` of a tab or node.
- SQL or driver calls added to the app instead of libdearsql.
- Lost user data: a path that closes tabs, drops drafts or deletes rows without the user asking (the session store's `saveTabs` replaces a workspace's list, so saving an empty list on teardown deletes everything).
- Errors swallowed into empty results where the user then sees "no rows" instead of the error.
- Secrets or credentials in logs, commits or plain-text storage.

Flag as non-blocking:

- Missing tests for new logic (UI behaviour gets a `ui_tests` case; pure code a `sql_format_tests` case).
- Hard-coded colours or spacing, menus not opened through `imshell`, unstable ImGui IDs.
- A user-visible change without the matching website docs or changelog line.

Do not flag formatting (clang-format handles it) or the style of untouched code.
