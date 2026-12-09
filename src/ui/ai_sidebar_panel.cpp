#include "ui/ai_sidebar_panel.hpp"
#include "imshell/menu.hpp"

#include "IconsFontAwesome6.h"
#include "application.hpp"
#include "database/async_helper.hpp"
#include "database/cassandra.hpp"
#include "database/connection_url.hpp"
#include "database/database_node.hpp"
#include "database/file_database.hpp"
#include "database/mongodb.hpp"
#include "database/mongodb/mongodb_database_node.hpp"
#include "database/mssql.hpp"
#include "database/mssql/mssql_database_node.hpp"
#include "database/mysql.hpp"
#include "database/mysql/mysql_database_node.hpp"
#include "database/oracle.hpp"
#include "database/oracle/oracle_database_node.hpp"
#include "database/postgres/postgres_database_node.hpp"
#include "database/postgresql.hpp"
#include "database/s3.hpp"
#include "imgui.h"
#include "imgui_internal.h"
#include "imshell/button.hpp"
#include "imshell/spinner.hpp"
#include "themes.hpp"
#include "ui/ai_settings_dialog.hpp"
#include "ui/markdown_text.hpp"
#include "utils/app_paths.hpp"
#include "utils/reaper.hpp"
#include <acp/log.hpp>
#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <format>
#include <iomanip>
#include <mutex>
#include <regex>
#include <spdlog/spdlog.h>
#include <sstream>

using json = nlohmann::json;

namespace {
    // session/load replays the injected intro, schema and chip blocks as user text; keep only what
    // the user typed
    std::string stripInjectedContext(std::string s) {
        static const std::regex intro(R"(You are helping with a [\s\S]*?not open\.)");
        static const std::regex ctx(R"re(<context ref="(dearsql://[^"]*)">[\s\S]*?</context>)re");
        s = std::regex_replace(s, intro, "");
        std::vector<std::string> refs{
            "dearsql://schema"}; // always known, even if its <context> block is missing
        for (std::sregex_iterator it(s.begin(), s.end(), ctx), end; it != end; ++it) {
            refs.push_back((*it)[1].str());
        }
        s = std::regex_replace(s, ctx, "");
        for (const auto& ref : refs) {
            for (auto p = s.find(ref); p != std::string::npos; p = s.find(ref, p)) {
                s.erase(p, ref.size());
            }
        }
        const auto b = s.find_first_not_of(" \t\n\r");
        return b == std::string::npos ? "" : s.substr(b, s.find_last_not_of(" \t\n\r") - b + 1);
    }
    struct ApiModelOption {
        const char* label;
        const char* model;
        AIProvider provider;
    };
    constexpr ApiModelOption API_MODELS[] = {
        {"claude-opus-5", "claude-opus-5", AIProvider::ANTHROPIC},
        {"claude-sonnet-5", "claude-sonnet-5", AIProvider::ANTHROPIC},
        {"claude-haiku-4-5", "claude-haiku-4-5", AIProvider::ANTHROPIC},
        {"gpt-5.6", "gpt-5.6", AIProvider::OPENAI},
        {"gpt-5.6-terra", "gpt-5.6-terra", AIProvider::OPENAI},
        {"gpt-5.6-luna", "gpt-5.6-luna", AIProvider::OPENAI},
        {"gemini-3.8-flash", "gemini-3.8-flash", AIProvider::GEMINI},
        {"gemini-3.1-pro", "gemini-3.1-pro-preview", AIProvider::GEMINI},
    };
    constexpr int API_MODEL_COUNT = sizeof(API_MODELS) / sizeof(API_MODELS[0]);
    constexpr int MENTION_MAX_VISIBLE = 8;
    // schema loads the picker may kick off per rebuild. bounded because a server can
    // hold dozens of databases and each load opens a connection to one of them --
    // typing '@' must not fan out to all of them at once
    constexpr int CONTEXT_AUTOLOAD_MAX_NODES = 8;
    constexpr double CONTEXT_REBUILD_INTERVAL = 0.25; // seconds

    struct SlashCommand {
        const char* name;
        const char* help;
    };
    constexpr SlashCommand CLIENT_COMMANDS[] = {
        {"new", "Start a fresh agent session"},
        {"clear", "Clear the conversation"},
    };
    constexpr int CLIENT_COMMAND_COUNT = sizeof(CLIENT_COMMANDS) / sizeof(CLIENT_COMMANDS[0]);

    // input box metrics, shared by the height calc and the renderer.
    // the container pads all four sides, the frame padding insets the text on top of
    // that -- kept small at the bottom so the controls row sits close to the border
    constexpr float INPUT_CONTAINER_PAD_X = Theme::Spacing::M;
    constexpr float INPUT_CONTAINER_PAD_Y = Theme::Spacing::S;
    constexpr float INPUT_FRAME_PAD_X = Theme::Spacing::M;
    constexpr float INPUT_FRAME_PAD_Y = Theme::Spacing::M;
    constexpr float INPUT_ROW_GAP = Theme::Spacing::S;
    constexpr float INPUT_BOTTOM_MARGIN = Theme::Spacing::M;
    constexpr float INPUT_TEXT_SLACK = 2.0f;
    constexpr float INPUT_ROUNDING = Theme::Radius::Md; // as buttons and fields
    constexpr float INPUT_MAX_LINES = 8.0f;
    constexpr const char* INPUT_HINT = "Ask about your database";

    // height of the icon row under the text. deliberately independent of
    // style.FramePadding: the renderer pushes its own padding, so GetFrameHeight() there
    // disagrees with the value the height calc sees, leaving the text field a few pixels
    // short -- which shows a scrollbar and makes the text drift while typing.
    float inputControlsHeight() {
        return ImGui::GetTextLineHeight() + Theme::Spacing::S * 2.0f;
    }

    const char* dbTypeLabel(DatabaseType type) {
        switch (type) {
        case DatabaseType::SQLITE:
            return "SQLite";
        case DatabaseType::DUCKDB:
            return "DuckDB";
        case DatabaseType::POSTGRESQL:
            return "PostgreSQL";
        case DatabaseType::REDSHIFT:
            return "Redshift";
        case DatabaseType::MYSQL:
            return "MySQL";
        case DatabaseType::MARIADB:
            return "MariaDB";
        case DatabaseType::TIDB:
            return "TiDB";
        case DatabaseType::COCKROACHDB:
            return "CockroachDB";
        case DatabaseType::MONGODB:
            return "MongoDB";
        case DatabaseType::REDIS:
            return "Redis";
        case DatabaseType::MSSQL:
            return "SQL Server";
        case DatabaseType::ORACLE:
            return "Oracle";
        case DatabaseType::CASSANDRA:
            return "Cassandra";
        case DatabaseType::SCYLLADB:
            return "ScyllaDB";
        case DatabaseType::S3:
            return "S3";
        }
        return "SQL";
    }

    // Working directory handed to the agent. Deliberately a scratch dir of our own:
    // agents carry their own file and shell tools that do not go through ACP, so a
    // cwd of $HOME would point them at everything and pull in stray project config.
    std::string agentWorkingDir() {
        const std::filesystem::path dir = AppPaths::ensureSubdir("agent");
        if (dir.empty()) {
            spdlog::warn("could not create the agent working directory");
            return AppPaths::dataDir().string();
        }
        return dir.string();
    }

    bool isWordChar(char c) {
        return std::isalnum(static_cast<unsigned char>(c)) || c == '_' || c == '.' || c == '$';
    }

    constexpr float CHIP_PAD_X = Theme::Spacing::M;
    constexpr float CHIP_PAD_Y = Theme::Spacing::S;

    float chipHeight() {
        return ImGui::GetTextLineHeight() + CHIP_PAD_Y * 2.0f;
    }

    float chipWidth(const std::string& label) {
        // text, the close glyph, and padding on both ends
        return ImGui::CalcTextSize(label.c_str()).x + CHIP_PAD_X * 2.0f +
               ImGui::GetTextLineHeight() + Theme::Spacing::S;
    }

    std::string tableDdlText(const Table& table, bool isView) {
        std::string out = std::format("{} {}\n", isView ? "View" : "Table", table.name);
        for (const auto& col : table.columns) {
            out += "  " + col.name + " " + col.type;
            if (col.isPrimaryKey) {
                out += " PRIMARY KEY";
            }
            if (col.isNotNull) {
                out += " NOT NULL";
            }
            out += "\n";
        }
        for (const auto& fk : table.foreignKeys) {
            out += std::format("  FOREIGN KEY {} -> {}.{}\n", fk.sourceColumn, fk.targetTable,
                               fk.targetColumn);
        }
        return out;
    }
} // namespace

const char* AISidebarPanel::contextKindIcon(ContextItem::Kind kind) {
    switch (kind) {
    case ContextItem::Kind::Database:
        return ICON_FA_DATABASE;
    case ContextItem::Kind::View:
        return ICON_FA_EYE;
    case ContextItem::Kind::Sequence:
        return ICON_FA_LIST_OL;
    case ContextItem::Kind::Table:
        break;
    }
    return ICON_FA_TABLE;
}

namespace {
    // the api key the agent would read from its env, if the user saved one for that vendor
    bool hasSavedApiKeyFor(const std::string& agentId) {
        auto* appState = Application::getInstance().getAppState();
        const char* key = agentId.find("gemini") != std::string::npos   ? "ai_api_key_gemini"
                          : agentId.find("codex") != std::string::npos  ? "ai_api_key_openai"
                          : agentId.find("claude") != std::string::npos ? "ai_api_key_anthropic"
                                                                        : nullptr;
        return key && !appState->getSetting(key, "").empty();
    }

    // library warnings the user should see (bad message, write failed); drained by tick()
    std::mutex g_acpWarnMutex;
    std::vector<std::string> g_acpWarnings;

    constexpr double AGENT_START_TIMEOUT_S = 30.0;
    // before the agent answers: bun x installs an npm agent on its first start
    constexpr double AGENT_INSTALL_TIMEOUT_S = 300.0;
} // namespace

AISidebarPanel::AISidebarPanel(std::shared_ptr<DatabaseInterface> db)
    : apiClient_(std::make_unique<AIClient>()), apiChat_(std::make_unique<AIChatState>(nullptr)),
      db_(std::move(db)) {
    // route acp-cpp logging into ours, once
    static const bool configured = [] {
        acp::setLogger([](acp::LogLevel level, const std::string& msg) {
            switch (level) {
            case acp::LogLevel::Debug:
                spdlog::debug("ACP: {}", msg);
                break;
            case acp::LogLevel::Info:
                spdlog::info("ACP: {}", msg);
                break;
            case acp::LogLevel::Warn:
            case acp::LogLevel::Error: {
                spdlog::warn("ACP: {}", msg);
                // a stray reply (grok answers its own "skills-reload") is the agent's
                // business: logged, not shown
                if (msg.starts_with("response for unknown request id"))
                    break;
                std::lock_guard lock(g_acpWarnMutex);
                g_acpWarnings.push_back(msg);
                break;
            }
            }
        });
        return true;
    }();
    (void)configured;
}

AISidebarPanel::~AISidebarPanel() {
    saveCurrentSession();
    stopAgent();
}

// ---------------------------------------------------------------- backends

bool AISidebarPanel::isAcpBackend() const {
    return backendIndex_ < static_cast<int>(agentDefs_.size());
}

const AcpAgentDef* AISidebarPanel::currentAgentDef() const {
    const auto& cat = agentDefs_;
    if (backendIndex_ >= 0 && backendIndex_ < static_cast<int>(cat.size())) {
        return &cat[static_cast<size_t>(backendIndex_)];
    }
    return nullptr; // custom or api key
}

std::vector<std::string> AISidebarPanel::currentInvocation(std::string& missingReason) {
    if (const AcpAgentDef* def = currentAgentDef()) {
        if (auto inv = AcpAgents::resolveInvocation(*def)) {
            return *inv;
        }
        // npm agents and registry binaries set themselves up: the card says so
        missingReason = def->npmPackage.empty() && def->registryId.empty()
                            ? std::format("{} is not installed.", def->name)
                            : "";
        return {};
    }
    missingReason = "No agent selected.";
    return {};
}

void AISidebarPanel::ensureSettingsLoaded() {
    if (settingsLoaded_) {
        return;
    }
    auto* appState = Application::getInstance().getAppState();
    agentDefs_ = AcpAgents::catalog();
    backendIndex_ =
        backendIndexFor(appState->getSetting("ai_sidebar_backend", agentDefs_.front().id));
    mcpEnabled_ = appState->getSetting("ai_mcp_enabled", "1") == "1";
    settingsLoaded_ = true;
}

void AISidebarPanel::switchBackend(int newIndex) {
    if (newIndex == backendIndex_) {
        return;
    }
    // sessions are per backend
    saveCurrentSession();
    items_.clear();
    selectedContext_.clear();
    writesAllowed_.clear(); // "allow for this chat" ends with the chat
    currentSessionId_ = 0;
    resumeSessionId_.clear();
    backendIndex_ = newIndex;
    stopAgent();
    agentWarmupDone_ = false;
    agentMissing_ = false;
    agentMissingReason_.clear();
    sentSchemaContext_ = false;
    Application::getInstance().getAppState()->setSetting("ai_sidebar_backend", backendId());
}

std::string AISidebarPanel::backendId() const {
    if (backendIndex_ >= 0 && backendIndex_ < static_cast<int>(agentDefs_.size())) {
        return agentDefs_[static_cast<size_t>(backendIndex_)].id;
    }
    return "api";
}

int AISidebarPanel::backendIndexFor(const std::string& id) const {
    if (id == "api") {
        return static_cast<int>(agentDefs_.size());
    }
    for (size_t i = 0; i < agentDefs_.size(); ++i) {
        if (agentDefs_[i].id == id) {
            return static_cast<int>(i);
        }
    }
    return 0; // unknown ids (the retired "custom") fall back to the first agent
}

void AISidebarPanel::stopAgent() {
    // stopping the agent waits up to a second for it to exit; keep that off the ui thread.
    // on the reaper, so quitting drains it instead of racing static destruction
    if (acp_)
        Reaper::dispose(std::move(acp_));
    agentCommands_.clear();
    agentConfigOptions_.clear();
    // nothing is left to serve, so close the port rather than leave it listening
    mcp_.stop();
    pendingPromptBlocks_ = json::array();
}

bool AISidebarPanel::isBusy() const {
    if (acp_ && (acp_->isTurnActive() || !pendingPromptBlocks_.empty())) {
        return true;
    }
    return apiClient_->isStreaming() || apiChat_->isBuildingPrompt();
}

// ---------------------------------------------------------------- sessions

void AISidebarPanel::saveCurrentSession() {
    const auto first = std::find_if(items_.begin(), items_.end(),
                                    [](const Item& item) { return item.kind == Item::Kind::User; });
    if (first == items_.end()) {
        return;
    }
    std::string title = first->text.substr(0, first->text.find('\n'));
    if (title.size() > 80) {
        title = title.substr(0, 80) + "…";
    }

    std::string acpSessionId;
    std::string transcript;
    if (isAcpBackend()) {
        acpSessionId = acp_ ? acp_->sessionId() : "";
        if (acpSessionId.empty()) {
            return; // nothing to resume yet
        }
    } else {
        // only text kinds occur on the api backend
        json rows = json::array();
        for (const auto& item : items_) {
            rows.push_back({{"kind", static_cast<int>(item.kind)},
                            {"text", item.text},
                            {"note", item.contextNote}});
        }
        transcript = rows.dump();
    }
    auto* appState = Application::getInstance().getAppState();
    const int id = appState->saveAiSession(currentSessionId_, db_ ? db_->getConnectionId() : 0,
                                           backendId(), acpSessionId, title, transcript);
    if (id > 0) {
        currentSessionId_ = id;
    }
}

void AISidebarPanel::startNewSession() {
    saveCurrentSession();
    items_.clear();
    selectedContext_.clear();
    writesAllowed_.clear(); // "allow for this chat" ends with the chat
    currentSessionId_ = 0;
    resumeSessionId_.clear();
    sentSchemaContext_ = false;
    if (isAcpBackend()) {
        stopAgent();
        agentWarmupDone_ = false; // bring the replacement session straight back up
    } else {
        apiChat_->cancelAsyncPrompt();
        apiClient_->cancel();
    }
    focusInput_ = true;
}

void AISidebarPanel::openSession(const AiSession& session) {
    if (session.id == currentSessionId_) {
        return;
    }
    ensureSettingsLoaded();
    switchBackend(backendIndexFor(session.backend)); // no-op when already on it
    saveCurrentSession();
    items_.clear();
    selectedContext_.clear();
    writesAllowed_.clear(); // "allow for this chat" ends with the chat
    currentSessionId_ = session.id;
    if (isAcpBackend()) {
        stopAgent();
        resumeSessionId_ = session.acpSessionId;
        agentWarmupDone_ = false;  // render() restarts the agent, which replays the history
        sentSchemaContext_ = true; // the loaded session already had it
    } else {
        apiChat_->cancelAsyncPrompt();
        apiClient_->cancel();
        auto* appState = Application::getInstance().getAppState();
        const json rows = json::parse(appState->getAiSessionTranscript(session.id), nullptr, false);
        for (const auto& row : rows.is_array() ? rows : json::array()) {
            items_.push_back({.kind = static_cast<Item::Kind>(row.value("kind", 0)),
                              .text = row.value("text", ""),
                              .contextNote = row.value("note", "")});
        }
    }
    scrollToBottom_ = true;
    focusInput_ = true;
}

// ---------------------------------------------------------------- context

std::vector<AISidebarPanel::NodeRef> AISidebarPanel::collectNodes() const {
    std::vector<NodeRef> nodes;

    for (const auto& db : Application::getInstance().getDatabases()) {
        if (!db || !db->isConnected()) {
            continue;
        }
        const auto type = db->getConnectionInfo().type;
        const std::string conn = db->getConnectionInfo().name;

        if (isFileDatabase(type)) {
            if (auto* fileDb = dynamic_cast<FileDatabase*>(db.get())) {
                nodes.push_back({conn, fileDb});
            }
            continue;
        }

        auto collect = [&nodes, &conn]<typename T>(T* server) {
            if (!server) {
                return;
            }
            for (auto& [name, node] : server->getDatabaseDataMap()) {
                if constexpr (std::is_same_v<T, PostgresDatabase>) {
                    if (node->schemasLoaded && !node->schemas.empty()) {
                        for (const auto& schema : node->schemas) {
                            nodes.push_back(
                                {conn + "." + name + "." + schema->getName(), schema.get()});
                        }
                        continue;
                    }
                }
                nodes.push_back({conn + "." + name, node.get()});
            }
        };

        switch (type) {
        case DatabaseType::POSTGRESQL:
        case DatabaseType::REDSHIFT:
        case DatabaseType::COCKROACHDB:
            collect(dynamic_cast<PostgresDatabase*>(db.get()));
            break;
        case DatabaseType::MYSQL:
        case DatabaseType::MARIADB:
        case DatabaseType::TIDB:
            collect(dynamic_cast<MySQLDatabase*>(db.get()));
            break;
        case DatabaseType::MONGODB:
            collect(dynamic_cast<MongoDBDatabase*>(db.get()));
            break;
        case DatabaseType::MSSQL:
            collect(dynamic_cast<MSSQLDatabase*>(db.get()));
            break;
        case DatabaseType::ORACLE:
            collect(dynamic_cast<OracleDatabase*>(db.get()));
            break;
        case DatabaseType::CASSANDRA:
        case DatabaseType::SCYLLADB:
            collect(dynamic_cast<CassandraDatabase*>(db.get()));
            break;
        default:
            break; // redis: no schema nodes
        }
    }

    std::sort(nodes.begin(), nodes.end(),
              [](const NodeRef& a, const NodeRef& b) { return a.label < b.label; });
    return nodes;
}

IDatabaseNode* AISidebarPanel::contextNode() {
    // whatever the user pinned wins; then the chat's own connection (never another
    // one's), then any node for an unbound panel
    for (const auto& item : selectedContext_) {
        if (item.node) {
            return item.node;
        }
    }
    const auto nodes = collectNodes();
    for (const auto& ref : nodes) {
        if (db_ && ref.node->ownerDatabase() == db_.get()) {
            return ref.node;
        }
    }
    return db_ || nodes.empty() ? nullptr : nodes.front().node;
}

void AISidebarPanel::syncContext() {
    const auto nodes = collectNodes();
    // the sidebar only polls these while the Databases tab is rendering, so an async
    // schema load started for the picker would otherwise never complete here
    for (const auto& ref : nodes) {
        if (ref.node) {
            ref.node->checkLoadingStatus();
        }
    }
    // drop pinned context whose node went away with a disconnect
    if (!selectedContext_.empty()) {
        std::erase_if(selectedContext_, [&nodes](const ContextItem& item) {
            // entries for closed connections carry no node; keep those
            return item.node != nullptr &&
                   std::none_of(nodes.begin(), nodes.end(),
                                [&item](const NodeRef& ref) { return ref.node == item.node; });
        });
    }
    // point the agent tools at what the user has selected
    if (IDatabaseNode* node = contextNode(); node && node->ownerDatabase()) {
        const auto& info = node->ownerDatabase()->getConnectionInfo();
        mcp_.setFocus(info.name, isFileDatabase(info.type) ? "" : node->getFullPath());
    } else if (db_) {
        // bound connection not loaded yet: still the default, at its default database
        mcp_.setFocus(db_->getConnectionInfo().name, "");
    } else {
        mcp_.setFocus("", "");
    }

    // publish every saved connection so the agent can see, and open, closed ones
    std::vector<McpConnectionInfo> connections;
    for (const auto& db : Application::getInstance().getDatabases()) {
        if (!db) {
            continue;
        }
        const auto info = db->getConnectionInfo();
        // object storage: the S3 tools, on the connection's client
        if (info.type == DatabaseType::S3) {
            auto s3db = std::dynamic_pointer_cast<S3Database>(db);
            connections.push_back(
                {info.name, "s3", db->isConnected(), nullptr, s3db ? s3db->client() : nullptr, info.envTag,
                 info.color});
            continue;
        }
        connections.push_back({info.name, databaseTypeToString(info.type), db->isConnected(),
                               db->isConnected() ? db->libConnection() : nullptr, nullptr, info.envTag,
                               info.color});
    }
    mcp_.setConnections(std::move(connections));

    serviceAgentConnectRequests();
    serviceAgentUiRequests();
}

namespace {
    // prod-tagged connections always ask, even after "allow for this chat"
    bool isProduction(const std::string& connection) {
        for (const auto& db : Application::getInstance().getDatabases()) {
            if (db && db->getConnectionInfo().name == connection) {
                std::string tag = db->getConnectionInfo().envTag;
                std::ranges::transform(tag, tag.begin(),
                                       [](unsigned char c) { return std::tolower(c); });
                return tag.starts_with("prod");
            }
        }
        return false;
    }

    // what the user sees for a URL: everything but the password
    std::string describeSpec(const std::string& spec) {
        if (!looksLikeConnectionUrl(spec))
            return spec;
        const auto parsed = parseConnectionUrl(spec);
        if (!parsed.ok)
            return spec;
        const auto& i = parsed.info;
        if (!i.path.empty())
            return std::format("{} {}", databaseTypeToString(i.type), i.path);
        auto text = std::format("{} {}{}@{}:{}/{}", databaseTypeToString(i.type), i.username,
                                i.password.empty() ? "" : ":***", i.host, i.port, i.database);
        if (i.ssh.enabled)
            text += std::format(" via ssh {}{}{}:{}", i.ssh.username, i.ssh.username.empty() ? "" : "@",
                                i.ssh.host, i.ssh.port);
        return text;
    }

    // on this machine: a file, or a server on loopback. an agent's add of one is not asked about
    bool isLocalSpec(const std::string& spec) {
        if (!looksLikeConnectionUrl(spec)) {
            std::error_code ec;
            return std::filesystem::exists(spec, ec);
        }
        const auto parsed = parseConnectionUrl(spec);
        if (!parsed.ok)
            return false;
        const auto& i = parsed.info;
        static constexpr std::string_view LOOPBACK[] = {"", "localhost", "127.0.0.1", "::1", "[::1]"};
        return !i.path.empty() || (!i.ssh.enabled && std::ranges::find(LOOPBACK, i.host) != std::end(LOOPBACK));
    }

    bool isAgentTag(const std::string& tag) {
        return tag == "agent" || tag.starts_with("agent-");
    }

    std::shared_ptr<DatabaseInterface> connectionNamed(const std::string& name) {
        for (const auto& db : Application::getInstance().getDatabases()) {
            if (db && db->getConnectionInfo().name == name)
                return db;
        }
        return nullptr;
    }

    // ui thread: the agent relabels one of its own, saved like the connection dialog does
    std::pair<bool, std::string> updateAgentConnection(const std::string& name, const std::string& newName,
                                                       const std::string& tag, const std::string& color) {
        auto& app = Application::getInstance();
        const auto db = connectionNamed(name);
        if (!db)
            return {false, name + " no longer exists"};
        auto live = db->getConnectionInfo();
        if (!isAgentTag(live.envTag)) // retagged while the question was up
            return {false, name + " is no longer tagged agent"};
        // saved with the remote host; the live one keeps the tunnel's local end
        auto info = db->savedConnectionInfo();
        for (auto* i : {&info, &live}) {
            i->name = newName;
            i->envTag = tag;
            i->color = color;
        }
        SavedConnection conn;
        conn.id = db->getConnectionId();
        conn.connectionInfo = info;
        conn.workspaceId = app.getCurrentWorkspaceId();
        if (!app.getAppState()->updateConnection(conn))
            return {false, "DearSQL could not save the change"};
        db->setConnectionInfo(live);
        return {true, newName};
    }

    // ui thread: removed like the sidebar's Remove does. never the chat's own connection: that
    // would close the tab answering this
    std::pair<bool, std::string> removeAgentConnection(const std::string& name, const DatabaseInterface* chatDb) {
        auto& app = Application::getInstance();
        const auto db = connectionNamed(name);
        if (!db)
            return {false, name + " no longer exists"};
        if (!isAgentTag(db->getConnectionInfo().envTag))
            return {false, name + " is no longer tagged agent"};
        if (db.get() == chatDb)
            return {false, "it is this chat's own connection; the user can remove it from the sidebar"};
        if (!app.getAppState()->deleteConnection(db->getConnectionId()))
            return {false, "DearSQL could not delete it"};
        // after the tabs are drawn: it closes the connection's tabs, which this runs inside
        if (auto* tabs = app.getTabManager())
            tabs->deferAfterRender([db] { Application::getInstance().removeDatabase(db); });
        else
            app.removeDatabase(db);
        return {true, name};
    }

    // ui thread: the agent's new connection, saved like the connection dialog does
    std::pair<bool, std::string> saveAgentConnection(const std::string& spec,
                                                     const std::string& name, const std::string& tag,
                                                     const std::string& color) {
        DatabaseConnectionInfo info;
        if (looksLikeConnectionUrl(spec)) {
            auto parsed = parseConnectionUrl(spec);
            if (!parsed.ok)
                return {false, parsed.error};
            info = std::move(parsed.info);
            if (info.name.empty() && !info.path.empty()) // sqlite://, duckdb://
                info.name = std::filesystem::path(info.path).filename().string();
            if (info.name.empty())
                info.name = info.host + (info.database.empty() ? "" : "/" + info.database);
        } else if (std::filesystem::exists(spec)) {
            const auto ext = std::filesystem::path(spec).extension().string();
            info.type = (ext == ".duckdb" || ext == ".ddb" || dearsql::isCsvPath(spec))
                            ? DatabaseType::DUCKDB
                            : DatabaseType::SQLITE;
            info.readOnly = dearsql::isXlsxPath(spec); // a workbook is queried, never written
            info.path = std::filesystem::absolute(spec).string();
            info.name = std::filesystem::path(spec).filename().string();
        } else {
            return {false, "'" + spec + "' is not a connection URL or an existing file"};
        }
        if (!name.empty())
            info.name = name;

        auto& app = Application::getInstance();
        for (const auto& db : app.getDatabases()) {
            if (db && db->getConnectionInfo().name == info.name)
                return {false, "a connection named '" + info.name + "' already exists"};
        }
        if (!app.canAddConnection())
            return {false, "the free tier's connection limit is reached"};
        // labelled as the agent's: grouped in the sidebar, and its to manage
        info.color = color;
        info.envTag = tag;
        SavedConnection conn;
        conn.connectionInfo = info;
        conn.workspaceId = app.getCurrentWorkspaceId();
        const int id = app.saveConnection(conn);
        if (id <= 0)
            return {false, "DearSQL could not save the connection"};
        auto db = DatabaseFactory::createDatabase(info);
        db->setConnectionId(id);
        app.addDatabase(db);
        return {true, info.name};
    }
} // namespace

void AISidebarPanel::serviceAgentUiRequests() {
    using Kind = DbMcpServer::UiRequest::Kind;
    while (auto request = mcp_.takeUiRequest()) {
        if (request->settled)
            continue; // timed out before it was shown
        if (request->kind == Kind::Write && writesAllowed_.contains(request->connection) &&
            !isProduction(request->connection)) {
            if (!request->settled.exchange(true))
                request->reply.set_value({true, ""});
            continue;
        }
        // a database on this machine: saved without asking, and said so in the chat
        if (request->kind == Kind::SaveConnection && isLocalSpec(request->connection)) {
            if (request->settled.exchange(true))
                continue;
            auto result = saveAgentConnection(request->connection, request->text, request->tag, request->color);
            items_.push_back({.kind = result.first ? Item::Kind::Info : Item::Kind::Error,
                              .text = result.first ? std::format("Added the connection {} ({}, tag {})",
                                                                 result.second, describeSpec(request->connection),
                                                                 request->tag)
                                                   : "Could not add " + describeSpec(request->connection) + ": " +
                                                         result.second});
            request->reply.set_value(std::move(result));
            scrollToBottom_ = true;
            continue;
        }
        Item item;
        item.kind = Item::Kind::Approval;
        switch (request->kind) { // kept on the item: the request goes once answered
        case Kind::Write:
            item.text = ICON_FA_TRIANGLE_EXCLAMATION " Run a change?";
            break;
        case Kind::SaveConnection:
            item.text = ICON_FA_PLUG " Save a new connection?";
            break;
        case Kind::UpdateConnection:
            item.text = ICON_FA_PEN " Change a connection the agent added?";
            break;
        case Kind::RemoveConnection:
            item.text = ICON_FA_TRASH " Remove a connection the agent added?";
            break;
        }
        item.approval = std::move(request);
        items_.push_back(std::move(item));
        scrollToBottom_ = true;
    }
}

void AISidebarPanel::answerApproval(Item& item, bool ok, bool allowForChat) {
    using Kind = DbMcpServer::UiRequest::Kind;
    auto& request = *item.approval;
    item.permissionAnswered = true;
    if (request.settled.exchange(true)) { // the tool gave up waiting
        item.permissionChoice = "Expired";
        item.approval.reset();
        return;
    }
    std::pair<bool, std::string> result{true, ""};
    if (!ok) {
        item.permissionChoice = "Rejected";
        result = {false, "the user rejected it"};
    } else if (request.kind == Kind::Write) {
        if (allowForChat)
            writesAllowed_.insert(request.connection);
        item.permissionChoice = allowForChat ? "Allowed for this chat" : "Run";
    } else if (request.kind == Kind::SaveConnection) {
        result = saveAgentConnection(request.connection, request.text, request.tag, request.color);
        item.permissionChoice = result.first ? "Saved as " + result.second : result.second;
    } else if (request.kind == Kind::UpdateConnection) {
        result = updateAgentConnection(request.connection, request.text, request.tag, request.color);
        item.permissionChoice = result.first ? "Changed" : result.second;
    } else {
        result = removeAgentConnection(request.connection, db_.get());
        item.permissionChoice = result.first ? "Removed" : result.second;
    }
    request.reply.set_value(std::move(result));
    item.approval.reset();
}


void AISidebarPanel::serviceAgentConnectRequests() {
    // the tool handler blocks on the http thread; opening a connection has to happen
    // here, on the ui thread, and report back when the async connect settles
    if (pendingConnectDb_) {
        pendingConnectDb_->checkConnectionStatusAsync();
        const auto info = pendingConnectDb_->getConnectionInfo();
        if (pendingConnectDb_->isConnected()) {
            mcp_.finishConnectRequest(true, std::format("Connected to {}.", info.name), info.name);
            pendingConnectDb_.reset();
        } else if (!pendingConnectDb_->isConnecting() &&
                   pendingConnectDb_->hasAttemptedConnection()) {
            const std::string error = pendingConnectDb_->getLastConnectionError();
            mcp_.finishConnectRequest(false, error.empty() ? "unknown error" : error, info.name);
            pendingConnectDb_.reset();
        }
        return;
    }

    const auto request = mcp_.takeConnectRequest();
    if (!request) {
        return;
    }

    std::shared_ptr<DatabaseInterface> target;
    for (const auto& db : Application::getInstance().getDatabases()) {
        if (db && db->getConnectionInfo().name == *request) {
            target = db;
            break;
        }
    }
    if (!target) {
        mcp_.finishConnectRequest(false, "no saved connection by that name", *request);
        return;
    }
    if (target->isConnected()) {
        mcp_.finishConnectRequest(true, std::format("{} is already connected.", *request),
                                  *request);
        return;
    }

    target->startConnectionAsync();
    pendingConnectDb_ = target;
    items_.push_back(
        {.kind = Item::Kind::Info, .text = std::format("Agent is connecting to {}...", *request)});
    scrollToBottom_ = true;
}

std::string AISidebarPanel::schemaOverview(IDatabaseNode* node) const {
    if (!node || !node->isTablesLoaded()) {
        return "(schema not loaded yet)";
    }
    std::string out;
    for (const auto& table : node->getTables()) {
        out += std::format("Table {} (", table.name);
        for (size_t i = 0; i < table.columns.size(); ++i) {
            if (i > 0) {
                out += ", ";
            }
            out += table.columns[i].name + " " + table.columns[i].type;
        }
        out += ")\n";
        if (out.size() > 16 * 1024) {
            out += "...\n";
            return out;
        }
    }
    if (node->isViewsLoaded()) {
        for (const auto& view : node->getViews()) {
            out += std::format("View {}\n", view.name);
        }
    }
    return out;
}

void AISidebarPanel::rebuildContextCandidates() {
    contextCandidates_.clear();
    int loadBudget = CONTEXT_AUTOLOAD_MAX_NODES;

    // closed connections are offered too: the agent can open one with connect_database
    for (const auto& db : Application::getInstance().getDatabases()) {
        if (db && !db->isConnected() && db->getConnectionInfo().type != DatabaseType::S3) {
            contextCandidates_.push_back({ContextItem::Kind::Database, db->getConnectionInfo().name,
                                          "not connected", nullptr});
        }
    }

    for (const auto& ref : collectNodes()) {
        if (!ref.node) {
            continue;
        }
        contextCandidates_.push_back({ContextItem::Kind::Database, ref.label, "", ref.node});

        // schema is loaded lazily on sidebar expand; the picker needs it too, so pull
        // it in for nodes the user has not opened yet
        if (loadBudget > 0 && !ref.node->isTablesLoaded() && !ref.node->isLoadingTables()) {
            ref.node->startTablesLoadAsync(false);
            --loadBudget;
        }
        if (loadBudget > 0 && !ref.node->isViewsLoaded() && !ref.node->isLoadingViews()) {
            ref.node->startViewsLoadAsync(false);
            --loadBudget;
        }

        if (ref.node->isTablesLoaded()) {
            for (const auto& table : ref.node->getTables()) {
                contextCandidates_.push_back(
                    {ContextItem::Kind::Table, table.name, ref.label, ref.node});
            }
        }
        if (ref.node->isViewsLoaded()) {
            for (const auto& view : ref.node->getViews()) {
                contextCandidates_.push_back(
                    {ContextItem::Kind::View, view.name, ref.label, ref.node});
            }
        }
        for (const auto& seq : ref.node->getSequences()) {
            contextCandidates_.push_back({ContextItem::Kind::Sequence, seq, ref.label, ref.node});
        }
    }
}

std::string AISidebarPanel::contextItemText(const ContextItem& item) const {
    if (!item.node) {
        // a saved connection that is not open yet; point the agent at the tool for it
        return std::format("Database \"{}\" is saved in DearSQL but not connected yet. "
                           "Open it with the connect_database tool (name: \"{}\"), then "
                           "inspect it with list_tables and run_query.\n",
                           item.name, item.name);
    }
    switch (item.kind) {
    case ContextItem::Kind::Database:
        return std::format("Database {} ({})\n{}", item.name,
                           dbTypeLabel(item.node->getDatabaseType()), schemaOverview(item.node));
    case ContextItem::Kind::Table:
    case ContextItem::Kind::View: {
        const bool isView = item.kind == ContextItem::Kind::View;
        const auto& list = isView ? item.node->getViews() : item.node->getTables();
        for (const auto& table : list) {
            if (table.name == item.name) {
                return tableDdlText(table, isView);
            }
        }
        return std::format("{} {}\n", isView ? "View" : "Table", item.name);
    }
    case ContextItem::Kind::Sequence:
        return std::format("Sequence {} in {}\n", item.name, item.owner);
    }
    return "";
}

json AISidebarPanel::buildPromptBlocks(const std::string& text) {
    json blocks = json::array();

    if (!sentSchemaContext_) {
        IDatabaseNode* node = contextNode();
        std::string intro = "You are helping with a ";
        if (node) {
            intro += std::string(dbTypeLabel(node->getDatabaseType())) + " database";
        } else {
            intro += "database (none connected yet)";
        }
        intro += " inside DearSQL, a desktop SQL client. Prefer answering with SQL in "
                 "```sql code blocks. Do not modify files. If the DearSQL MCP tools are "
                 "available, use them: list_databases shows the saved connections, "
                 "connect_database opens one that is not connected yet, and list_tables "
                 "and run_query inspect the open database. Connect on your own when you "
                 "need a database that is not open.";
        blocks.push_back({{"type", "text"}, {"text", intro}});
        // only dump the whole schema when the user has not pinned anything specific
        if (node && selectedContext_.empty()) {
            blocks.push_back({{"type", "resource"},
                              {"resource",
                               {{"uri", "dearsql://schema"},
                                {"mimeType", "text/plain"},
                                {"text", schemaOverview(node)}}}});
        }
        sentSchemaContext_ = true;
    }

    blocks.push_back({{"type", "text"}, {"text", text}});

    for (const auto& item : selectedContext_) {
        const std::string body = contextItemText(item);
        if (body.empty()) {
            continue;
        }
        blocks.push_back({{"type", "resource"},
                          {"resource",
                           {{"uri", "dearsql://context/" + item.name},
                            {"mimeType", "text/plain"},
                            {"text", body}}}});
    }
    return blocks;
}

// ---------------------------------------------------------------- sending

void AISidebarPanel::sendMessage() {
    std::string text(inputBuf_);
    const auto start = text.find_first_not_of(" \t\n\r");
    if (start == std::string::npos) {
        return;
    }
    // one prompt in flight; a second would overwrite the queued blocks
    if (isBusy()) {
        return;
    }
    text = text.substr(start, text.find_last_not_of(" \t\n\r") - start + 1);

    std::string note;
    for (const auto& item : selectedContext_) {
        note += (note.empty() ? "" : ", ") + item.name;
    }
    items_.push_back({.kind = Item::Kind::User,
                      .text = text,
                      .contextNote = note.empty() ? "" : "context: " + note});
    inputBuf_[0] = '\0';
    cursorPos_ = 0;
    mentionOpen_ = false;
    scrollToBottom_ = true;
    focusInput_ = true;

    if (isAcpBackend()) {
        sendAcp(text);
    } else {
        sendApi(text);
    }
    // the context rode along with this message; start the next one clean
    selectedContext_.clear();
}

void AISidebarPanel::sendAcp(const std::string& text) {
    // resolve the pinned context into blocks NOW. the chips are cleared as soon as the
    // message is queued, so deferring this until the session is ready would send the
    // message with its context already gone -- which is every first message, since the
    // agent is still starting up then.
    queueOrSendAcp(buildPromptBlocks(text));
}

bool AISidebarPanel::ensureAgentStarted() {
    if (acp_ && acp_->isRunning()) {
        return true;
    }

    std::string reason;
    const auto argv = currentInvocation(reason);
    if (argv.empty()) {
        agentMissing_ = true;
        agentMissingReason_ = reason;
        return false;
    }
    agentMissing_ = false;

    std::string mcpUrl;
    if (mcpEnabled_) {
        if (mcp_.start()) {
            mcpUrl = mcp_.url();
        }
        syncContext();
    }

    acp_ = std::make_unique<AcpClient>();
    // keys pasted into AI Settings double as agent credentials
    auto* appState = Application::getInstance().getAppState();
    const std::vector<std::pair<std::string, std::string>> keys = {
        {"ANTHROPIC_API_KEY", appState->getSetting("ai_api_key_anthropic", "")},
        {"OPENAI_API_KEY", appState->getSetting("ai_api_key_openai", "")},
        {"GEMINI_API_KEY", appState->getSetting("ai_api_key_gemini", "")},
    };
    auto [ok, err] = acp_->start(argv, agentWorkingDir(), mcpUrl, "dearsql",
                                 mcpUrl.empty() ? std::string{} : mcp_.token(),
                                 std::exchange(resumeSessionId_, std::string{}), keys,
                                 appState->getSetting("acp_auth_" + backendId(), ""));
    if (!ok) {
        items_.push_back({.kind = Item::Kind::Error, .text = err});
        acp_.reset();
        return false;
    }
    agentStartedAt_ = ImGui::GetTime();
    agentStartWarned_ = false;
    agentInitialized_ = false;
    return true;
}

void AISidebarPanel::queueOrSendAcp(json blocks) {
    if (acp_ && acp_->isSessionReady()) {
        acp_->prompt(blocks);
        return;
    }
    if (acp_ && acp_->isRunning()) {
        pendingPromptBlocks_ = std::move(blocks); // session still being created
        return;
    }
    if (ensureAgentStarted() || agentMissing_) {
        // hold the message until the session is ready, or until the agent is installed
        pendingPromptBlocks_ = std::move(blocks);
    }
}

void AISidebarPanel::sendApi(const std::string& text) {
    auto* appState = Application::getInstance().getAppState();
    const AIProvider provider = API_MODELS[apiModelIndex_].provider;
    std::string apiKey = appState->getSetting(apiKeySettingFor(provider), "");
    if (apiKey.empty()) {
        apiKey = appState->getSetting("ai_api_key", "");
    }
    if (apiKey.empty()) {
        items_.push_back({.kind = Item::Kind::Error,
                          .text = "No API key configured — open AI Settings, or switch to a "
                                  "coding agent above."});
        return;
    }

    // request history: user/assistant turns only
    std::vector<AIChatMessage> request;
    for (const auto& item : items_) {
        if (item.kind == Item::Kind::User) {
            request.push_back({"user", item.text});
        } else if (item.kind == Item::Kind::Assistant && !item.text.empty()) {
            request.push_back({"assistant", item.text});
        }
    }

    // fold the pinned context into the last user message. the legacy system prompt
    // already carries the full schema, so skip the schema block here
    sentSchemaContext_ = true;
    const json blocks = buildPromptBlocks(text);
    std::string mentionContext;
    for (const auto& block : blocks) {
        if (block.value("type", "") == "resource") {
            mentionContext += block["resource"].value("text", "") + "\n";
        }
    }
    if (!mentionContext.empty() && !request.empty()) {
        request.back().content += "\n\n[Referenced objects]\n" + mentionContext;
    }

    apiChat_->setDatabaseNode(contextNode());
    const std::string model = API_MODELS[apiModelIndex_].model;
    apiChat_->buildSystemPromptAsync(
        [this, provider, apiKey, model, request](std::string systemPrompt) {
            apiClient_->sendStreaming(provider, apiKey, model, systemPrompt, request);
        });
}

AISidebarPanel::Item* AISidebarPanel::findToolItem(const std::string& toolId) {
    for (auto it = items_.rbegin(); it != items_.rend(); ++it) {
        if (it->kind == Item::Kind::Tool && it->toolId == toolId) {
            return &*it;
        }
    }
    return nullptr;
}

void AISidebarPanel::pollAcp() {
    if (!acp_) {
        return;
    }

    acp_->tick(); // deferred restarts (sign-in) happen here, on the ui thread
    bool agentGone = false;
    for (auto& ev : acp_->drainEvents()) {
        switch (ev.type) {
        case AcpEvent::Type::SessionReady:
            if (!pendingPromptBlocks_.empty()) {
                acp_->prompt(std::exchange(pendingPromptBlocks_, json::array()));
            }
            break;
        case AcpEvent::Type::MessageDelta:
            if (items_.empty() || items_.back().kind != Item::Kind::Assistant) {
                items_.push_back({.kind = Item::Kind::Assistant});
            }
            items_.back().text += ev.text;
            scrollToBottom_ = true;
            break;
        case AcpEvent::Type::UserMessageDelta:
            if (items_.empty() || items_.back().kind != Item::Kind::User) {
                items_.push_back({.kind = Item::Kind::User});
                replayUserRaw_.clear();
            }
            replayUserRaw_ += ev.text;
            items_.back().text = stripInjectedContext(replayUserRaw_);
            scrollToBottom_ = true;
            break;
        case AcpEvent::Type::ThoughtDelta:
            if (items_.empty() || items_.back().kind != Item::Kind::Thought) {
                items_.push_back({.kind = Item::Kind::Thought});
            }
            items_.back().text += ev.text;
            scrollToBottom_ = true;
            break;
        case AcpEvent::Type::ToolCall:
        case AcpEvent::Type::ToolCallUpdate: {
            Item* item = findToolItem(ev.tool.id);
            if (!item) {
                items_.push_back({.kind = Item::Kind::Tool, .toolId = ev.tool.id});
                item = &items_.back();
            }
            if (!ev.tool.title.empty()) {
                item->toolTitle = ev.tool.title;
            }
            if (!ev.tool.status.empty()) {
                item->toolStatus = ev.tool.status;
            }
            if (!ev.tool.output.empty()) {
                item->toolOutput += ev.tool.output;
            }
            scrollToBottom_ = true;
            break;
        }
        case AcpEvent::Type::Commands:
            agentCommands_ = std::move(ev.commands);
            break;
        case AcpEvent::Type::ConfigOptions: {
            agentConfigOptions_ = std::move(ev.configOptions);
            // the model last picked for this agent, over its own default (codex's comes
            // from ~/.codex/config.toml, which may name one the account can't use)
            const std::string saved = Application::getInstance().getAppState()->getSetting(
                "acp_model_" + backendId(), "");
            for (const auto& option : agentConfigOptions_) {
                if (saved.empty() || !acp_ || option.category != "model" || option.type != "select")
                    continue;
                const bool offered = std::ranges::any_of(
                    option.options, [&](const auto& o) { return o.value == saved; });
                if (offered && option.currentValue != saved)
                    acp_->setConfigOption(option.id, saved);
                break;
            }
            break;
        }
        case AcpEvent::Type::Plan: {
            Item* planItem = nullptr;
            for (auto it = items_.rbegin(); it != items_.rend(); ++it) {
                if (it->kind == Item::Kind::Plan) {
                    planItem = &*it;
                    break;
                }
            }
            if (!planItem) {
                items_.push_back({.kind = Item::Kind::Plan});
                planItem = &items_.back();
            }
            planItem->plan = std::move(ev.plan);
            scrollToBottom_ = true;
            break;
        }
        case AcpEvent::Type::Permission: {
            Item item;
            item.kind = Item::Kind::Permission;
            item.permission = std::move(ev.permission);
            items_.push_back(std::move(item));
            scrollToBottom_ = true;
            break;
        }
        case AcpEvent::Type::AuthRequired: {
            // whatever we remembered did not work (or nothing was remembered)
            Application::getInstance().getAppState()->setSetting("acp_auth_" + backendId(), "");
            Item item;
            item.kind = Item::Kind::Auth;
            item.authMethods = std::move(ev.authMethods);
            items_.push_back(std::move(item));
            scrollToBottom_ = true;
            break;
        }
        case AcpEvent::Type::TurnEnded:
            if (ev.text == "refusal") {
                items_.push_back({.kind = Item::Kind::Info, .text = "The agent declined."});
            } else if (ev.text == "max_tokens" || ev.text == "max_turn_requests") {
                items_.push_back({.kind = Item::Kind::Info, .text = "Turn stopped: " + ev.text});
            }
            break;
        case AcpEvent::Type::Info:
            items_.push_back({.kind = Item::Kind::Info, .text = ev.text});
            scrollToBottom_ = true;
            break;
        case AcpEvent::Type::Error: {
            std::string text = ev.text;
            if (const AcpAgentDef* def = currentAgentDef();
                def && text.find("uth") != std::string::npos) {
                text += "\n" + def->authHint;
            }
            items_.push_back({.kind = Item::Kind::Error, .text = std::move(text)});
            scrollToBottom_ = true;
            break;
        }
        case AcpEvent::Type::Exited:
            if (!ev.text.empty()) // why it died, as the agent put it
                items_.push_back({.kind = Item::Kind::Error, .text = ev.text});
            items_.push_back(
                {.kind = Item::Kind::Info, .text = "Agent exited. Next message restarts it."});
            agentGone = true;
            scrollToBottom_ = true;
            break;
        }
    }
    if (agentGone) {
        stopAgent();
        sentSchemaContext_ = false;
    }
}

void AISidebarPanel::pollApi() {
    apiChat_->pollAsyncPrompt();
    if (!apiClient_->isStreaming() && !apiClient_->isDone()) {
        return;
    }
    const std::string deltas = apiClient_->drainDeltas();
    if (!deltas.empty()) {
        if (items_.empty() || items_.back().kind != Item::Kind::Assistant) {
            items_.push_back({.kind = Item::Kind::Assistant});
        }
        items_.back().text += deltas;
        scrollToBottom_ = true;
    }
    if (apiClient_->consumeDone() && !apiClient_->isStreaming()) {
        if (const std::string error = apiClient_->getError(); !error.empty()) {
            items_.push_back({.kind = Item::Kind::Error, .text = error});
        }
        scrollToBottom_ = true;
    }
}

void AISidebarPanel::tick() {
    ensureSettingsLoaded();

    {
        std::vector<std::string> warnings;
        {
            std::lock_guard lock(g_acpWarnMutex);
            warnings.swap(g_acpWarnings);
        }
        for (const auto& w : warnings) {
            items_.push_back({.kind = Item::Kind::Error, .text = "Agent protocol: " + w});
            scrollToBottom_ = true;
        }
    }
    // a browser sign-in can take minutes: the clock starts once it is done. so can an install
    // before the first answer: the clock starts again at the answer
    const bool initialized = acp_ && acp_->isInitialized();
    if ((acp_ && acp_->isSigningIn()) || initialized != agentInitialized_)
        agentStartedAt_ = ImGui::GetTime();
    agentInitialized_ = initialized;
    // a spinner forever is the worst outcome; say what is going on
    const double limit = initialized ? AGENT_START_TIMEOUT_S : AGENT_INSTALL_TIMEOUT_S;
    if (acp_ && acp_->isRunning() && !acp_->isSessionReady() && !agentStartWarned_ &&
        ImGui::GetTime() - agentStartedAt_ > limit) {
        agentStartWarned_ = true;
        std::string text;
        if (!initialized) {
            text = std::format("The agent has not answered after {:.0f}s. Its first start "
                               "downloads it, which can take minutes on a slow connection.",
                               limit);
        } else {
            text = std::format("The agent has not opened a session after {:.0f}s. It may be "
                               "waiting for a sign-in in another window, or failing to start.",
                               limit);
            if (const AcpAgentDef* def = currentAgentDef())
                text += "\n" + def->authHint;
        }
        items_.push_back({.kind = Item::Kind::Error, .text = std::move(text)});
        scrollToBottom_ = true;
    }

    const bool settingsOpen = AISettingsDialog::instance().isOpen();
    if (settingsDialogWasOpen_ && !settingsOpen) {
        const bool enabled =
            Application::getInstance().getAppState()->getSetting("ai_mcp_enabled", "1") == "1";
        if (enabled != mcpEnabled_) {
            mcpEnabled_ = enabled;
            stopAgent();
        }
    }
    settingsDialogWasOpen_ = settingsOpen;

    syncContext();
    if (isAcpBackend()) {
        pollAcp();
    } else {
        pollApi();
    }

    const bool busy = isBusy();
    if (wasBusy_ && !busy) {
        saveCurrentSession(); // a turn just finished
    }
    wasBusy_ = busy;
}

void AISidebarPanel::render() {
    ensureSettingsLoaded(); // first render lands before the first tick
    // warm up only once the tab has actually been shown
    if (!agentWarmupDone_ && isAcpBackend()) {
        agentWarmupDone_ = true;
        ensureAgentStarted();
    }

    renderHeader();
    ImGui::Separator();

    // the message list owns all the scrolling; never let it collapse to a negative
    // size, which imgui would read as "fill minus n" and overflow the tab.
    // the footer is the spacing imgui adds after the list, the input box itself, and a
    // margin below it -- under-reserving here is what clipped the input's bottom edge.
    const float inputH = computeInputHeight();
    // chips and input are inset by M on each side (renderInputArea)
    const float chipsHeight =
        contextChipsHeight(ImGui::GetContentRegionAvail().x - Theme::Spacing::M * 2.0f);
    const float footerHeight =
        ImGui::GetStyle().ItemSpacing.y + chipsHeight + inputH + INPUT_BOTTOM_MARGIN;
    const float availHeight =
        std::max(ImGui::GetContentRegionAvail().y - footerHeight, ImGui::GetTextLineHeight());

    const auto& colors = Application::getInstance().getCurrentColors();
    if (ImGui::BeginChild("##ai_side_messages", ImVec2(-1, availHeight), false)) {
        if (agentMissing_ && isAcpBackend()) {
            renderInstallCard();
        }
        if (items_.empty() && !agentMissing_) {
            // the tab warms the agent up on open, so say so instead of showing a hint
            // that invites input the session cannot accept yet
            const std::string warming = agentStartingLabel();
            const std::string text =
                warming.empty() ? "Ask about your database, or type @ to reference a table."
                                : warming;
            const float availW = ImGui::GetContentRegionAvail().x;
            constexpr float spinnerRadius = 6.0f;
            const float spinnerW =
                warming.empty() ? 0.0f : spinnerRadius * 2.0f + Theme::Spacing::S;
            const ImVec2 textSize =
                ImGui::CalcTextSize(text.c_str(), nullptr, false, availW * 0.8f);
            ImGui::SetCursorPos(ImVec2((availW - textSize.x - spinnerW) * 0.5f,
                                       (ImGui::GetContentRegionAvail().y - textSize.y) * 0.5f));
            if (!warming.empty()) {
                imshell::Spinner("##ai_warmup", spinnerRadius, 2, ImGui::GetColorU32(colors.warning));
                ImGui::SameLine(0, Theme::Spacing::S);
                ImGui::AlignTextToFramePadding();
            }
            ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + availW * 0.8f);
            ImGui::TextColored(colors.mutedForeground, "%s", text.c_str());
            ImGui::PopTextWrapPos();
        } else {
            renderMessages();
        }
        if (scrollToBottom_) {
            ImGui::SetScrollHereY(1.0f);
            scrollToBottom_ = false;
        }
    }
    ImGui::EndChild();

    // pinned context sits above the input box rather than inside its border
    renderContextChips(ImGui::GetContentRegionAvail().x - Theme::Spacing::M * 2.0f);
    renderInputArea();
}

void AISidebarPanel::renderHeader() {
    const auto& colors = Application::getInstance().getCurrentColors();
    const ImGuiStyle& style = ImGui::GetStyle();
    const auto& cat = agentDefs_;
    const int apiIndex = static_cast<int>(cat.size());
    const bool isApi = backendIndex_ == apiIndex;

    const char* currentLabel =
        isApi ? "API key" : cat[static_cast<size_t>(backendIndex_)].name.c_str();

    // size a combo to its longest entry rather than a share of the sidebar
    const auto comboWidth = [&style](const std::vector<std::string>& labels) {
        float widest = 0.0f;
        for (const auto& label : labels) {
            widest = std::max(widest, ImGui::CalcTextSize(label.c_str()).x);
        }
        return widest + ImGui::GetFrameHeight() + style.FramePadding.x * 2.0f;
    };

    std::vector<std::string> backendLabels;
    for (const auto& def : cat) {
        backendLabels.push_back(def.name);
    }
    backendLabels.emplace_back("API key");

    std::vector<std::string> modelLabels;
    for (const auto& model : API_MODELS) {
        modelLabels.emplace_back(model.label);
    }
    const acp::ConfigOption* agentModelOption = nullptr;
    for (const auto& option : agentConfigOptions_) {
        if (option.category == "model" && option.type == "select" && !option.options.empty()) {
            agentModelOption = &option;
            break;
        }
    }
    std::vector<std::string> agentModelLabels;
    std::string agentModelLabel;
    if (agentModelOption) {
        for (const auto& option : agentModelOption->options) {
            agentModelLabels.push_back(option.name.empty() ? option.value : option.name);
        }
        const std::string current = agentModelOption->currentValue.is_string()
                                        ? agentModelOption->currentValue.get<std::string>()
                                        : std::string{};
        for (const auto& option : agentModelOption->options) {
            if (option.value == current) {
                agentModelLabel = option.name.empty() ? option.value : option.name;
                break;
            }
        }
        if (agentModelLabel.empty()) {
            agentModelLabel = agentModelOption->name.empty() ? "Model" : agentModelOption->name;
        }
    }

    ImGui::Dummy(ImVec2(0.0f, Theme::Spacing::XS));
    ImGui::AlignTextToFramePadding();
    ImGui::TextColored(colors.mutedForeground, ICON_FA_ROBOT);
    ImGui::SameLine(0, Theme::Spacing::S);

    // the sidebar renders inside children with zero WindowPadding; combo popups and
    // tooltips inherit it, so without this their contents sit flush against the edges
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(Theme::Spacing::M, Theme::Spacing::S));

    // the settings gear follows the pickers
    const float iconW = ImGui::CalcTextSize(ICON_FA_GEAR).x + style.FramePadding.x * 2.0f;
    const float rowAvail = ImGui::GetContentRegionAvail().x - iconW - Theme::Spacing::S;
    float backendW = comboWidth(backendLabels);
    float modelW = isApi              ? comboWidth(modelLabels)
                   : agentModelOption ? comboWidth(agentModelLabels)
                                      : 0.0f;
    const bool hasModelPicker = isApi || agentModelOption;
    if (const float wanted = backendW + modelW + (hasModelPicker ? style.ItemSpacing.x : 0.0f);
        wanted > rowAvail && wanted > 0.0f) {
        const float scale = rowAvail / wanted;
        backendW *= scale;
        modelW *= scale;
    }

    ImGui::SetNextItemWidth(backendW);
    if (imshell::BeginSelect("##ai_backend", currentLabel)) {
        for (int i = 0; i < static_cast<int>(cat.size()); ++i) {
            if (ImGui::Selectable(cat[static_cast<size_t>(i)].name.c_str(), backendIndex_ == i)) {
                switchBackend(i);
            }
        }
        if (ImGui::Selectable("API key", backendIndex_ == apiIndex)) {
            switchBackend(apiIndex);
        }
        imshell::EndSelect();
    }

    // the model picker shares the row with the backend picker
    if (isApi) {
        ImGui::SameLine(0, Theme::Spacing::S);
        ImGui::SetNextItemWidth(modelW);
        if (imshell::BeginSelect("##ai_api_model", API_MODELS[apiModelIndex_].label)) {
            for (int i = 0; i < API_MODEL_COUNT; ++i) {
                if (ImGui::Selectable(API_MODELS[i].label, apiModelIndex_ == i)) {
                    apiModelIndex_ = i;
                }
            }
            imshell::EndSelect();
        }
    } else if (agentModelOption) {
        ImGui::SameLine(0, Theme::Spacing::S);
        ImGui::SetNextItemWidth(modelW);
        if (imshell::BeginSelect("##acp_model", agentModelLabel.c_str())) {
            const std::string current = agentModelOption->currentValue.is_string()
                                            ? agentModelOption->currentValue.get<std::string>()
                                            : std::string{};
            for (const auto& option : agentModelOption->options) {
                const std::string label = option.name.empty() ? option.value : option.name;
                const bool selected = option.value == current;
                if (ImGui::Selectable(label.c_str(), selected) && acp_) {
                    acp_->setConfigOption(agentModelOption->id, option.value);
                    Application::getInstance().getAppState()->setSetting("acp_model_" + backendId(),
                                                                         option.value);
                }
                if (!option.description.empty() && ImGui::IsItemHovered()) {
                    ImGui::SetTooltip("%s", option.description.c_str());
                }
            }
            imshell::EndSelect();
        }
    }
    // api keys and the agent database toggle live in the same dialog, so every backend
    // gets the gear
    ImGui::SameLine(0, Theme::Spacing::S);
    ImGui::PushStyleColor(ImGuiCol_Text, colors.mutedForeground);
    if (imshell::IconButton(ICON_FA_GEAR "###ai_settings")) {
        // open on the vendor behind the selected backend
        const std::string id = backendId();
        const bool google =
            id.find("gemini") != std::string::npos || id.find("antigravity") != std::string::npos;
        const AIProvider provider = isApi    ? API_MODELS[apiModelIndex_].provider
                                    : google ? AIProvider::GEMINI
                                    : id.find("codex") != std::string::npos ? AIProvider::OPENAI
                                                                            : AIProvider::ANTHROPIC;
        AISettingsDialog::instance().show(provider == AIProvider::GEMINI   ? "gemini"
                                          : provider == AIProvider::OPENAI ? "openai"
                                                                           : "anthropic");
    }
    ImGui::PopStyleColor();
    if (ImGui::IsItemHovered()) {
        ImGui::SetTooltip("AI settings");
    }
    ImGui::PopStyleVar();

    ImGui::Dummy(ImVec2(0.0f, Theme::Spacing::XS));
}

namespace {
    // what an agent needs is being downloaded (bun, a registry binary): no details
    void renderSettingUp(const std::string& name) {
        const auto& colors = Application::getInstance().getCurrentColors();
        imshell::Spinner("##setup_spinner", 6.0f, 2, ImGui::GetColorU32(colors.mutedForeground));
        ImGui::SameLine(0, Theme::Spacing::S);
        ImGui::TextColored(colors.mutedForeground, "Setting up %s...", name.c_str());
    }

    void renderSetupFailed(const std::string& name, const std::string& error,
                           const std::function<void()>& retry) {
        const auto& colors = Application::getInstance().getCurrentColors();
        ImGui::PushTextWrapPos(ImGui::GetContentRegionAvail().x);
        ImGui::TextColored(colors.destructive, "Could not set up %s.%s%s", name.c_str(),
                           error.empty() ? "" : " ", error.c_str());
        ImGui::PopTextWrapPos();
        if (imshell::SmallButton("Retry##ai_setup_retry"))
            retry();
    }
} // namespace

void AISidebarPanel::renderInstallCard() {
    const auto& colors = Application::getInstance().getCurrentColors();
    const AcpAgentDef* def = currentAgentDef();
    pollRegistry();

    ImGui::Dummy(ImVec2(0, Theme::Spacing::M));
    ImGui::PushStyleColor(ImGuiCol_ChildBg, colors.muted);
    if (ImGui::BeginChild("##ai_install_card", ImVec2(-1, 0),
                          ImGuiChildFlags_Borders | ImGuiChildFlags_AutoResizeY)) {
        ImGui::Dummy(ImVec2(0, Theme::Spacing::S));
        ImGui::Indent(Theme::Spacing::M);
        if (!agentMissingReason_.empty()) {
            ImGui::PushTextWrapPos(ImGui::GetContentRegionAvail().x);
            ImGui::TextColored(colors.warning, "%s", agentMissingReason_.c_str());
            ImGui::PopTextWrapPos();
        }

        if (def) {
            if (!def->registryId.empty()) {
                renderRegistryDownload(*def);
            } else {
                // npm agents always run on the managed bun: fetch it without asking
                if (!bunDownloadStarted_ && !registry_.isBusy()) {
                    bunDownloadStarted_ = true;
                    registry_.startInstallBun();
                }
                if (registry_.isBusy())
                    renderSettingUp(def->name);
                else
                    renderSetupFailed(def->name, registry_.error(),
                                      [this] { registry_.startInstallBun(); });
            }
        }

        ImGui::Unindent(Theme::Spacing::M);
        ImGui::Dummy(ImVec2(0, Theme::Spacing::S));
    }
    ImGui::EndChild();
    ImGui::PopStyleColor();
    ImGui::Dummy(ImVec2(0, Theme::Spacing::M));
}

std::string AISidebarPanel::agentStartingLabel() const {
    if (!acp_ || !acp_->isRunning() || acp_->isSessionReady()) {
        return "";
    }
    const AcpAgentDef* def = currentAgentDef();
    return std::format("Starting {}...", def ? def->name : std::string("agent"));
}

// a finished download (Bun or an agent binary) lets the held message go out
void AISidebarPanel::pollRegistry() {
    if (!registry_.poll() || registry_.installedName().empty()) {
        return;
    }
    agentMissing_ = false;
    scrollToBottom_ = true;
    if (!pendingPromptBlocks_.empty()) {
        queueOrSendAcp(std::exchange(pendingPromptBlocks_, json::array()));
    }
}

// binary-only agents (Cursor, Antigravity): look the agent up in the registry
// and fetch its archive, without asking
void AISidebarPanel::renderRegistryDownload(const AcpAgentDef& def) {
    const auto& colors = Application::getInstance().getCurrentColors();

    if (!registryFetchStarted_) {
        registryFetchStarted_ = true;
        registry_.startFetch();
    }
    const AcpRegistryAgent* entry = registry_.fetched() ? registry_.find(def.registryId) : nullptr;
    if (entry && entry->hasBinary && !registry_.isBusy() && registryDownloadFor_ != def.id) {
        registryDownloadFor_ = def.id;
        registry_.startInstall(*entry);
    }

    ImGui::PushTextWrapPos(ImGui::GetContentRegionAvail().x);
    if (registry_.isBusy()) {
        renderSettingUp(def.name);
    } else if (registry_.fetched() && (!entry || !entry->hasBinary)) {
        ImGui::TextColored(colors.mutedForeground, "The ACP registry has no %s build for %s.",
                           def.name.c_str(), AcpRegistry::platformKey().c_str());
    } else {
        renderSetupFailed(def.name, registry_.error(), [this] {
            registryDownloadFor_.clear();
            if (!registry_.fetched())
                registry_.startFetch();
        });
    }
    ImGui::PopTextWrapPos();
}

void AISidebarPanel::renderMessages() {
    for (size_t i = 0; i < items_.size(); ++i) {
        renderItem(items_[i], i);
    }

    const bool busy = (acp_ && acp_->isTurnActive()) || apiClient_->isStreaming() ||
                      apiChat_->isBuildingPrompt() ||
                      (acp_ && acp_->isRunning() && !acp_->isSessionReady());
    if (busy) {
        ImGui::Spacing();
        // the list has no left padding; the arc's stroke would clip at the edge
        ImGui::SetCursorPosX(ImGui::GetCursorPosX() + Theme::Spacing::S);
        imshell::Spinner("##ai_side_spinner", 6.0f, 2, ImGui::GetColorU32(ImGuiCol_Text));
        if (const std::string warming = agentStartingLabel(); !warming.empty()) {
            ImGui::SameLine(0, Theme::Spacing::S);
            ImGui::TextColored(Application::getInstance().getCurrentColors().mutedForeground, "%s",
                               warming.c_str());
        }
    }
    ImGui::Dummy(ImVec2(0, Theme::Spacing::L)); // room above the input
}

void AISidebarPanel::renderItem(Item& item, size_t index) {
    const auto& colors = Application::getInstance().getCurrentColors();
    ImGui::PushID(static_cast<int>(index));
    if (index > 0) {
        ImGui::Dummy(ImVec2(0, Theme::Spacing::M));
    }
    ImGui::Indent(Theme::Spacing::M);

    switch (item.kind) {
    case Item::Kind::User:
        ImGui::TextColored(colors.mutedForeground, "You");
        renderTextWithCodeBlocks(item.text, index); // selectable, like the replies
        if (!item.contextNote.empty()) {
            ImGui::TextColored(colors.mutedForeground, "%s", item.contextNote.c_str());
        }
        break;

    case Item::Kind::Assistant:
        ImGui::TextColored(colors.mutedForeground, "Assistant");
        renderTextWithCodeBlocks(item.text, index);
        break;

    case Item::Kind::Thought: {
        ImGui::PushStyleColor(ImGuiCol_Text, colors.mutedForeground);
        if (ImGui::TreeNodeEx("Thinking...##thought", ImGuiTreeNodeFlags_SpanAvailWidth)) {
            ImGui::TextWrapped("%s", item.text.c_str());
            ImGui::TreePop();
        }
        ImGui::PopStyleColor();
        break;
    }

    case Item::Kind::Tool: {
        ImGui::Dummy(ImVec2(0, Theme::Spacing::S)); // room around the row
        const bool running = item.toolStatus == "pending" || item.toolStatus == "in_progress";
        const bool failed = item.toolStatus == "failed";
        if (running) {
            imshell::Spinner("##tool_spin", 5.0f, 2, ImGui::GetColorU32(colors.warning));
        } else {
            ImGui::TextColored(failed ? colors.destructive : colors.success,
                               failed ? ICON_FA_XMARK : ICON_FA_CHECK);
        }
        ImGui::SameLine(0, Theme::Spacing::M);
        const std::string title = item.toolTitle.empty() ? "Tool call" : item.toolTitle;
        if (item.toolOutput.empty()) {
            ImGui::TextColored(colors.mutedForeground, "%s", title.c_str());
        } else {
            if (ImGui::Selectable(title.c_str(), item.expanded)) {
                item.expanded = !item.expanded;
            }
            if (item.expanded) {
                ImGui::PushStyleColor(ImGuiCol_ChildBg, colors.sidebar);
                if (ImGui::BeginChild("##tool_out", ImVec2(-1, 0),
                                      ImGuiChildFlags_Borders | ImGuiChildFlags_AutoResizeY)) {
                    ImGui::PushTextWrapPos(ImGui::GetContentRegionAvail().x);
                    ImGui::TextColored(colors.mutedForeground, "%s", item.toolOutput.c_str());
                    ImGui::PopTextWrapPos();
                }
                ImGui::EndChild();
                ImGui::PopStyleColor();
            }
        }
        ImGui::Dummy(ImVec2(0, Theme::Spacing::S));
        break;
    }

    case Item::Kind::Plan:
        ImGui::TextColored(colors.mutedForeground, "Plan");
        for (const auto& entry : item.plan) {
            if (entry.status == "completed") {
                ImGui::TextColored(colors.success, ICON_FA_CIRCLE_CHECK);
            } else if (entry.status == "in_progress") {
                ImGui::TextColored(colors.warning, ICON_FA_CIRCLE_HALF_STROKE);
            } else {
                ImGui::TextColored(colors.mutedForeground, ICON_FA_CIRCLE);
            }
            ImGui::SameLine(0, Theme::Spacing::S);
            ImGui::TextWrapped("%s", entry.content.c_str());
        }
        break;

    case Item::Kind::Permission: {
        ImGui::TextColored(colors.warning, ICON_FA_TRIANGLE_EXCLAMATION " Permission");
        ImGui::TextWrapped("%s", item.permission.title.c_str());
        if (item.permissionAnswered) {
            ImGui::TextColored(colors.mutedForeground, "-> %s", item.permissionChoice.c_str());
        } else if (acp_) {
            for (size_t i = 0; i < item.permission.options.size(); ++i) {
                if (i > 0) {
                    ImGui::SameLine(0, Theme::Spacing::S);
                }
                const auto& opt = item.permission.options[i];
                const bool allow = opt.kind.starts_with("allow");
                if (imshell::SmallButton(std::format("{}##perm{}", opt.name, i).c_str(),
                                        allow ? imshell::ButtonVariant::Primary
                                              : imshell::ButtonVariant::Destructive)) {
                    acp_->respondPermission(item.permission.rpcId, opt.optionId);
                    item.permissionAnswered = true;
                    item.permissionChoice = opt.name;
                }
            }
        }
        break;
    }

    case Item::Kind::Approval: {
        using Kind = DbMcpServer::UiRequest::Kind;
        const auto* request = item.approval.get();
        ImGui::TextColored(colors.warning, "%s", item.text.c_str());
        const Kind kind = request ? request->kind : Kind::Write;
        if (request) {
            switch (kind) {
            case Kind::Write:
                ImGui::TextWrapped("On %s:", request->connection.c_str());
                ImGui::PushStyleColor(ImGuiCol_Text, colors.mutedForeground);
                ImGui::TextWrapped("%s", request->text.c_str());
                ImGui::PopStyleColor();
                break;
            case Kind::SaveConnection:
                ImGui::TextWrapped("%s%s, tag %s", describeSpec(request->connection).c_str(),
                                   request->text.empty() ? "" : (" as " + request->text).c_str(),
                                   request->tag.c_str());
                break;
            case Kind::UpdateConnection:
                ImGui::TextWrapped("%s -> %s, tag %s, %s", request->connection.c_str(), request->text.c_str(),
                                   request->tag.c_str(), request->color.empty() ? "no colour" : request->color.c_str());
                break;
            case Kind::RemoveConnection:
                ImGui::TextWrapped("%s (the saved connection only; the database is not touched)",
                                   request->connection.c_str());
                break;
            }
        }
        if (item.permissionAnswered || !request || request->settled) {
            ImGui::TextColored(colors.mutedForeground, "-> %s",
                               item.permissionChoice.empty() ? "Expired"
                                                             : item.permissionChoice.c_str());
        } else {
            const char* yes = kind == Kind::Write              ? "Run##approve"
                              : kind == Kind::SaveConnection   ? "Save##approve"
                              : kind == Kind::UpdateConnection ? "Change##approve"
                                                               : "Remove##approve";
            if (imshell::SmallButton(yes, kind == Kind::RemoveConnection ? imshell::ButtonVariant::Destructive
                                                                          : imshell::ButtonVariant::Primary)) {
                answerApproval(item, true);
            } else {
                if (kind == Kind::Write && !isProduction(request->connection)) {
                    ImGui::SameLine(0, Theme::Spacing::S);
                    if (imshell::SmallButton("Allow for this chat##approve"))
                        answerApproval(item, true, true);
                }
                if (item.approval) {
                    ImGui::SameLine(0, Theme::Spacing::S);
                    if (imshell::SmallButton(kind == Kind::RemoveConnection ? "Keep##approve" : "Reject##approve",
                                             kind == Kind::RemoveConnection ? imshell::ButtonVariant::Secondary
                                                                            : imshell::ButtonVariant::Destructive))
                        answerApproval(item, false);
                }
            }
        }
        break;
    }


    case Item::Kind::Auth: {
        ImGui::TextColored(colors.warning, ICON_FA_KEY " Sign in required");
        if (item.permissionAnswered) {
            ImGui::TextColored(colors.mutedForeground, "-> %s", item.permissionChoice.c_str());
            if (item.terminalSignIn && acp_) {
                ImGui::TextColored(colors.mutedForeground,
                                   "Finish signing in in the Terminal window, then continue.");
                if (imshell::SmallButton("Continue##auth_continue",
                                        imshell::ButtonVariant::Primary)) {
                    item.terminalSignIn = false;
                    acp_->retrySession();
                }
            }
        } else if (acp_ && !item.authMethods.empty()) {
            const acp::AuthMethod* picked = nullptr;
            for (size_t i = 0; i < item.authMethods.size(); ++i) {
                if (i > 0) {
                    ImGui::SameLine(0, Theme::Spacing::S);
                }
                const auto& m = item.authMethods[i];
                if (imshell::SmallButton(std::format("{}##auth{}", m.name, i).c_str(),
                                        imshell::ButtonVariant::Primary)) {
                    picked = &m;
                }
                if (!m.description.empty() && ImGui::IsItemHovered()) {
                    ImGui::SetTooltip("%s", m.description.c_str());
                }
            }
            // acted on after the loop: pushing to items_ moves the item `m` points into
            if (picked) {
                const acp::AuthMethod m = *picked;
                item.permissionAnswered = true;
                item.permissionChoice = m.name;
                if (m.type == "terminal") {
                    // like zed: the agent's own command plus the method's args, in a terminal
                    std::string reason;
                    auto argv = currentInvocation(reason);
                    argv.insert(argv.end(), m.args.begin(), m.args.end());
                    auto env = m.env;
                    if (const auto bun = AcpRegistry::bunPath();
                        bun && !argv.empty() && argv.front() == *bun) {
                        const auto extra = AcpRegistry::bunEnv();
                        env.insert(env.end(), extra.begin(), extra.end());
                    }
                    const std::string err = AcpAgents::openInTerminal(argv, env);
                    item.terminalSignIn = err.empty();
                    if (!err.empty())
                        items_.push_back({.kind = Item::Kind::Error, .text = err});
                } else {
                    acp_->authenticate(m.id);
                    Application::getInstance().getAppState()->setSetting("acp_auth_" + backendId(),
                                                                         m.id);
                    if (m.id.find("api") != std::string::npos && !hasSavedApiKeyFor(backendId())) {
                        items_.push_back({.kind = Item::Kind::Info,
                                          .text =
                                              "Tip: paste the key into AI Settings (API key "
                                              "backend, gear icon); it is handed to the agent."});
                    }
                }
            }
        } else if (const AcpAgentDef* def = currentAgentDef()) {
            ImGui::TextWrapped("%s", def->authHint.c_str());
        }
        break;
    }

    case Item::Kind::Info:
        ImGui::TextColored(colors.mutedForeground, "%s", item.text.c_str());
        break;

    case Item::Kind::Error:
        ImGui::PushTextWrapPos(ImGui::GetContentRegionAvail().x);
        ImGui::TextColored(colors.destructive, "%s", item.text.c_str());
        ImGui::PopTextWrapPos();
        break;
    }

    ImGui::Unindent(Theme::Spacing::M);
    ImGui::PopID();
}

void AISidebarPanel::renderTextWithCodeBlocks(const std::string& content, size_t index) {
    MarkdownText::render(content, std::format("side_{}", index));
}

// ---------------------------------------------------------------- input + mentions

namespace {
    int sidebarInputCallbackThunk(ImGuiInputTextCallbackData* data);
}

int aiSidebarInputCallback(void* dataPtr) {
    auto* data = static_cast<ImGuiInputTextCallbackData*>(dataPtr);
    auto* self = static_cast<AISidebarPanel*>(data->UserData);

    if (data->EventFlag == ImGuiInputTextFlags_CallbackAlways) {
        if (self->pendingReplaceStart_ >= 0 && self->pendingReplaceEnd_ <= data->BufTextLen) {
            data->DeleteChars(self->pendingReplaceStart_,
                              self->pendingReplaceEnd_ - self->pendingReplaceStart_);
            if (!self->pendingInsertText_.empty()) {
                data->InsertChars(self->pendingReplaceStart_, self->pendingInsertText_.c_str());
            }
            data->CursorPos =
                self->pendingReplaceStart_ + static_cast<int>(self->pendingInsertText_.size());
            self->pendingReplaceStart_ = -1;
            self->pendingReplaceEnd_ = -1;
            self->pendingInsertText_.clear();
        }
        // up/down drive the context picker. imgui forbids CallbackHistory alongside
        // Multiline (both bind the arrows), so the keys are read here and the caret
        // move they caused is undone, leaving the field where it was.
        if (self->mentionOpen_ && !self->mentionMatches_.empty()) {
            int delta = 0;
            if (ImGui::IsKeyPressed(ImGuiKey_UpArrow)) {
                delta = -1;
            } else if (ImGui::IsKeyPressed(ImGuiKey_DownArrow)) {
                delta = 1;
            }
            if (delta != 0) {
                const int count = static_cast<int>(self->mentionMatches_.size());
                self->mentionSel_ = ((self->mentionSel_ + delta) % count + count) % count;
                data->CursorPos = self->cursorPos_;
                data->SelectionStart = data->SelectionEnd = data->CursorPos;
            }
        }
        self->cursorPos_ = data->CursorPos;
    } else if (data->EventFlag == ImGuiInputTextFlags_CallbackCompletion) {
        if (self->mentionOpen_) {
            self->mentionAcceptRequested_ = true;
        }
    }
    return 0;
}

namespace {
    int sidebarInputCallbackThunk(ImGuiInputTextCallbackData* data) {
        return aiSidebarInputCallback(data);
    }
} // namespace

void AISidebarPanel::updateMentionState() {
    const std::string text(inputBuf_);
    const int cursor = std::min(cursorPos_, static_cast<int>(text.size()));

    int at = -1;
    PickerMode mode = PickerMode::None;

    // '/' opens the command list, but only as the first thing in the message so it
    // cannot fire inside ordinary text like "a/b"
    if (!text.empty() && text[0] == '/') {
        const auto space = text.find_first_of(" \t\n");
        if (space == std::string::npos || cursor <= static_cast<int>(space)) {
            at = 0;
            mode = PickerMode::Command;
        }
    }

    if (mode == PickerMode::None) {
        for (int i = cursor - 1; i >= 0; --i) {
            const char c = text[static_cast<size_t>(i)];
            if (c == '@') {
                at = i;
                break;
            }
            if (!isWordChar(c)) {
                break;
            }
        }
        // '@' must start a word
        if (at > 0 && isWordChar(text[static_cast<size_t>(at - 1)])) {
            at = -1;
        }
        if (at >= 0) {
            mode = PickerMode::Context;
        }
    }
    pickerMode_ = mode;

    if (at < 0) {
        mentionDismissedStart_ = -1; // trigger char deleted
    }
    if (at < 0 || at == mentionDismissedStart_) {
        mentionOpen_ = false;
        pickerMode_ = PickerMode::None;
        return;
    }
    if (at != mentionStart_) {
        mentionSel_ = 0;
        mentionDismissedStart_ = -1;
    }
    if (pickerMode_ == PickerMode::Command && at != mentionStart_ && isAcpBackend()) {
        // the agent only publishes its commands after session/new, so there is nothing
        // but our own to show until one is running
        ensureAgentStarted();
    }

    if (pickerMode_ == PickerMode::Context) {
        // rebuild on open, then poll: schema arrives asynchronously, so entries have to
        // be picked up after the fact. throttled so a large schema is not rebuilt every
        // frame
        const double now = ImGui::GetTime();
        if (at != mentionStart_ || contextCandidates_.empty() ||
            now - lastCandidateBuild_ > CONTEXT_REBUILD_INTERVAL) {
            rebuildContextCandidates();
            lastCandidateBuild_ = now;
        }
    }
    mentionStart_ = at;
    mentionFilter_ = text.substr(static_cast<size_t>(at) + 1, static_cast<size_t>(cursor - at - 1));

    std::string needle = mentionFilter_;
    std::transform(needle.begin(), needle.end(), needle.begin(),
                   [](unsigned char c) { return std::tolower(c); });

    mentionMatches_.clear();
    if (pickerMode_ == PickerMode::Command) {
        rebuildCommandEntries();
        for (int i = 0; i < static_cast<int>(commandEntries_.size()); ++i) {
            if (needle.empty() ||
                commandEntries_[static_cast<size_t>(i)].name.find(needle) != std::string::npos) {
                mentionMatches_.push_back(i);
            }
        }
    } else {
        for (int i = 0; i < static_cast<int>(contextCandidates_.size()); ++i) {
            const auto& item = contextCandidates_[static_cast<size_t>(i)];
            std::string hay = item.name + " " + item.owner;
            std::transform(hay.begin(), hay.end(), hay.begin(),
                           [](unsigned char c) { return std::tolower(c); });
            if (needle.empty() || hay.find(needle) != std::string::npos) {
                mentionMatches_.push_back(i);
            }
        }
    }
    // open even with nothing to offer: an empty picker still tells the user why
    mentionOpen_ = true;
    if (mentionSel_ >= static_cast<int>(mentionMatches_.size())) {
        mentionSel_ = 0;
    }
}

void AISidebarPanel::rebuildCommandEntries() {
    commandEntries_.clear();
    for (const auto& cmd : CLIENT_COMMANDS) {
        commandEntries_.push_back({cmd.name, cmd.help, true});
    }
    for (const auto& cmd : agentCommands_) {
        std::string help = cmd.description;
        if (!cmd.hint.empty()) {
            help += "  " + cmd.hint;
        }
        commandEntries_.push_back({cmd.name, help, false});
    }
    // stable, with client entries pushed first, so a name we define wins over an
    // agent command of the same name rather than the order being unspecified
    std::stable_sort(commandEntries_.begin(), commandEntries_.end(),
                     [](const CommandEntry& a, const CommandEntry& b) { return a.name < b.name; });
    commandEntries_.erase(
        std::unique(commandEntries_.begin(), commandEntries_.end(),
                    [](const CommandEntry& a, const CommandEntry& b) { return a.name == b.name; }),
        commandEntries_.end());
}

void AISidebarPanel::acceptPicked(int matchIndex) {
    if (matchIndex < 0 || matchIndex >= static_cast<int>(mentionMatches_.size())) {
        return;
    }
    const int index = mentionMatches_[static_cast<size_t>(matchIndex)];

    if (pickerMode_ == PickerMode::Command) {
        if (index < 0 || index >= static_cast<int>(commandEntries_.size())) {
            return;
        }
        const CommandEntry entry = commandEntries_[static_cast<size_t>(index)];

        // rewrite the "/cmd" token through the input callback: editing inputBuf_
        // directly would be ignored while imgui holds the field active
        pendingReplaceStart_ = 0;
        pendingReplaceEnd_ = static_cast<int>(std::strlen(inputBuf_));
        // an agent command is just prompt text, so leave it in the box for arguments;
        // ours runs here and the box is emptied
        pendingInsertText_ = entry.client ? "" : "/" + entry.name + " ";
        mentionOpen_ = false;
        mentionDismissedStart_ = -1;
        pickerMode_ = PickerMode::None;
        focusInput_ = true;
        if (entry.client) {
            runCommand(entry.name);
        }
        return;
    }
    addContext(contextCandidates_[static_cast<size_t>(index)]);
}

void AISidebarPanel::runCommand(const std::string& name) {
    if (name == "new") {
        startNewSession();
    } else if (name == "clear") {
        apiChat_->cancelAsyncPrompt();
        apiClient_->cancel();
        items_.clear();
        selectedContext_.clear();
    }
}

void AISidebarPanel::addContext(const ContextItem& item) {
    const std::string key = item.key();
    if (std::none_of(selectedContext_.begin(), selectedContext_.end(),
                     [&key](const ContextItem& c) { return c.key() == key; })) {
        selectedContext_.push_back(item);
    }
    // the picker consumed the "@filter" text; drop it from the buffer
    pendingReplaceStart_ = mentionStart_;
    pendingReplaceEnd_ = std::min(cursorPos_, static_cast<int>(std::strlen(inputBuf_)));
    pendingInsertText_.clear();
    mentionOpen_ = false;
    mentionDismissedStart_ = -1;
    focusInput_ = true;
}

void AISidebarPanel::renderMentionPopupAt(float x, float y, float width) {
    if (!mentionOpen_) {
        return;
    }
    const auto& colors = Application::getInstance().getCurrentColors();

    if (ImGui::IsKeyPressed(ImGuiKey_Escape)) {
        mentionOpen_ = false;
        mentionDismissedStart_ = mentionStart_;
        return;
    }

    ImGui::SetNextWindowPos(ImVec2(x, y), ImGuiCond_Always, ImVec2(0.0f, 1.0f));
    ImGui::SetNextWindowSize(ImVec2(width, 0));
    ImGui::PushStyleColor(ImGuiCol_WindowBg, colors.muted);
    ImGui::PushStyleColor(ImGuiCol_Border, colors.border);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(Theme::Spacing::M, Theme::Spacing::M));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, INPUT_ROUNDING);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 1.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(Theme::Spacing::S, Theme::Spacing::S));
    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(Theme::Spacing::S, Theme::Spacing::S));
    if (ImGui::Begin("##ai_mention_popup", nullptr,
                     ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize |
                         ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings |
                         ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoNav |
                         ImGuiWindowFlags_AlwaysAutoResize)) {
        // the sidebar takes focus as soon as the user types, which would sort this
        // unfocused window behind it; force it in front without stealing focus away
        // from the text field
        ImGui::BringWindowToDisplayFront(ImGui::GetCurrentWindow());
        if (mentionMatches_.empty()) {
            const char* empty = "No match";
            if (pickerMode_ == PickerMode::Context && contextCandidates_.empty()) {
                empty = "No database connected";
            } else if (pickerMode_ == PickerMode::Command) {
                empty = "No such command";
            }
            ImGui::TextColored(colors.mutedForeground, "%s", empty);
        }
        const int count = static_cast<int>(mentionMatches_.size());
        const int shown = std::min(count, MENTION_MAX_VISIBLE);
        // scroll the window of rows so the arrow-selected item stays on screen
        const int first = count > shown ? std::clamp(mentionSel_ - shown / 2, 0, count - shown) : 0;

        for (int i = first; i < first + shown; ++i) {
            const int index = mentionMatches_[static_cast<size_t>(i)];
            std::string row;
            std::string trailing;
            if (pickerMode_ == PickerMode::Command) {
                const auto& cmd = commandEntries_[static_cast<size_t>(index)];
                row = std::format("/{}##cmd{}", cmd.name, i);
                trailing = cmd.help;
            } else {
                const auto& item = contextCandidates_[static_cast<size_t>(index)];
                row = std::format("{}  {}##ctx{}", contextKindIcon(item.kind), item.name, i);
                trailing = item.owner;
            }
            if (ImGui::Selectable(row.c_str(), i == mentionSel_)) {
                acceptPicked(i);
            }
            if (!trailing.empty()) {
                ImGui::SameLine();
                ImGui::TextColored(colors.mutedForeground, "%s", trailing.c_str());
            }
        }
        if (mentionAcceptRequested_) {
            mentionAcceptRequested_ = false;
            acceptPicked(mentionSel_);
        }
    }
    ImGui::End();
    ImGui::PopStyleVar(5);
    ImGui::PopStyleColor(2);
}

float AISidebarPanel::contextChipsHeight(float availWidth) const {
    if (selectedContext_.empty()) {
        return 0.0f;
    }
    const float chipH = chipHeight();
    float x = 0.0f;
    int rows = 1;
    for (const auto& item : selectedContext_) {
        const float w = chipWidth(item.name);
        if (x > 0.0f && x + w > availWidth) {
            ++rows;
            x = 0.0f;
        }
        x += w + Theme::Spacing::XS;
    }
    return static_cast<float>(rows) * chipH + static_cast<float>(rows - 1) * Theme::Spacing::XS +
           Theme::Spacing::XS;
}

void AISidebarPanel::renderContextChips(float availWidth) {
    if (selectedContext_.empty()) {
        return;
    }
    ImGui::SetCursorPosX(ImGui::GetCursorPosX() + Theme::Spacing::M); // in line with the input
    const auto& colors = Application::getInstance().getCurrentColors();
    ImDrawList* drawList = ImGui::GetWindowDrawList();
    const float chipH = chipHeight();
    const float closeW = ImGui::GetTextLineHeight();
    const ImVec2 origin = ImGui::GetCursorScreenPos();

    float x = 0.0f;
    float y = 0.0f;
    int removeIndex = -1;

    for (size_t i = 0; i < selectedContext_.size(); ++i) {
        const auto& item = selectedContext_[i];
        const float w = chipWidth(item.name);
        if (x > 0.0f && x + w > availWidth) {
            x = 0.0f;
            y += chipH + Theme::Spacing::XS;
        }
        const ImVec2 p(origin.x + x, origin.y + y);

        drawList->AddRectFilled(p, ImVec2(p.x + w, p.y + chipH),
                                ImGui::GetColorU32(imshell::Pressed(colors.accent)), chipH * 0.5f);
        drawList->AddText(ImVec2(p.x + CHIP_PAD_X, p.y + CHIP_PAD_Y),
                          ImGui::GetColorU32(colors.foreground), item.name.c_str());

        ImGui::PushID(static_cast<int>(i));
        ImGui::SetCursorScreenPos(ImVec2(p.x + w - closeW - CHIP_PAD_X, p.y));
        ImGui::InvisibleButton("##ctx_close", ImVec2(closeW + CHIP_PAD_X, chipH));
        const bool hovered = ImGui::IsItemHovered();
        if (ImGui::IsItemClicked()) {
            removeIndex = static_cast<int>(i);
        }
        ImGui::PopID();

        drawList->AddText(ImVec2(p.x + w - closeW - CHIP_PAD_X, p.y + CHIP_PAD_Y),
                          ImGui::GetColorU32(hovered ? colors.destructive : colors.mutedForeground),
                          ICON_FA_XMARK);
        x += w + Theme::Spacing::XS;
    }

    if (removeIndex >= 0) {
        selectedContext_.erase(selectedContext_.begin() + removeIndex);
    }
    ImGui::SetCursorScreenPos(ImVec2(origin.x, origin.y + y + chipH + Theme::Spacing::XS));
}

float AISidebarPanel::computeInputHeight() const {
    const float lineH = ImGui::GetTextLineHeight();
    const float wrapW =
        ImGui::GetContentRegionAvail().x - INPUT_CONTAINER_PAD_X * 2.0f - INPUT_FRAME_PAD_X * 2.0f;

    float textH = lineH;
    if (inputBuf_[0] != '\0' && wrapW > 0.0f) {
        textH = std::max(textH, ImGui::CalcTextSize(inputBuf_, nullptr, false, wrapW).y);
        // CalcTextSize ignores a trailing newline; keep the caret's line visible
        if (inputBuf_[std::strlen(inputBuf_) - 1] == '\n') {
            textH += lineH;
        }
    }
    // a hair of slack so rounding can never make the content outgrow the frame by a
    // pixel, which would pop a scrollbar, narrow the wrap width and add another line
    textH = std::min(textH, lineH * INPUT_MAX_LINES) + INPUT_TEXT_SLACK;

    return INPUT_CONTAINER_PAD_Y * 2.0f + textH + INPUT_FRAME_PAD_Y * 2.0f + INPUT_ROW_GAP +
           inputControlsHeight();
}

void AISidebarPanel::renderInputArea() {
    const auto& colors = Application::getInstance().getCurrentColors();
    const float containerHeight = computeInputHeight();
    const float controlsHeight = inputControlsHeight();

    ImGui::PushStyleColor(ImGuiCol_ChildBg, colors.muted);
    ImGui::PushStyleColor(ImGuiCol_Border, colors.border);
    ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, INPUT_ROUNDING);
    ImGui::PushStyleVar(ImGuiStyleVar_ChildBorderSize, 1.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding,
                        ImVec2(INPUT_CONTAINER_PAD_X, INPUT_CONTAINER_PAD_Y));

    ImVec2 inputRectMin{};
    // inset like the transcript and the pickers, not edge to edge
    ImGui::SetCursorPosX(ImGui::GetCursorPosX() + Theme::Spacing::M);
    const float boxWidth = ImGui::GetContentRegionAvail().x - Theme::Spacing::M;
    const ImVec2 boxMin = ImGui::GetCursorScreenPos();

    if (ImGui::BeginChild("##ai_side_input", ImVec2(boxWidth, containerHeight),
                          ImGuiChildFlags_Borders)) {
        ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, 0.0f);
        ImGui::PushStyleVar(ImGuiStyleVar_FramePadding,
                            ImVec2(INPUT_FRAME_PAD_X, INPUT_FRAME_PAD_Y));
        ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing,
                            ImVec2(ImGui::GetStyle().ItemSpacing.x, INPUT_ROW_GAP));
        ImGui::PushStyleColor(ImGuiCol_FrameBg, ImVec4(0, 0, 0, 0));
        ImGui::PushStyleColor(ImGuiCol_FrameBgHovered, ImVec4(0, 0, 0, 0));
        ImGui::PushStyleColor(ImGuiCol_FrameBgActive, ImVec4(0, 0, 0, 0));

        if (focusInput_) {
            ImGui::SetKeyboardFocusHere();
            focusInput_ = false;
        }

        // Enter sends, Shift+Enter inserts a newline (CtrlEnterForNewLine flips Enter's
        // role; imgui always treats Shift+Enter as a newline). CallbackHistory is not
        // allowed alongside Multiline -- both bind up/down -- so mentions are picked with
        // Tab or the mouse instead of the arrow keys.
        const float inputH =
            containerHeight - INPUT_CONTAINER_PAD_Y * 2.0f - INPUT_ROW_GAP - controlsHeight;
        const bool submitted = ImGui::InputTextMultiline(
            "##ai_side_text", inputBuf_, sizeof(inputBuf_), ImVec2(-1, inputH),
            ImGuiInputTextFlags_EnterReturnsTrue | ImGuiInputTextFlags_CtrlEnterForNewLine |
                ImGuiInputTextFlags_WordWrap | ImGuiInputTextFlags_CallbackAlways |
                ImGuiInputTextFlags_CallbackCompletion,
            sidebarInputCallbackThunk, this);
        inputRectMin = ImGui::GetItemRectMin();

        // InputTextMultiline has no hint variant, so draw the placeholder ourselves
        if (inputBuf_[0] == '\0') {
            ImGui::GetWindowDrawList()->AddText(
                ImVec2(inputRectMin.x + INPUT_FRAME_PAD_X, inputRectMin.y + INPUT_FRAME_PAD_Y),
                ImGui::GetColorU32(colors.mutedForeground), INPUT_HINT);
        }

        ImGui::PopStyleColor(3);
        ImGui::PopStyleVar(2); // FrameBorderSize, FramePadding

        updateMentionState();

        if (submitted) {
            if (mentionOpen_ && !mentionMatches_.empty()) {
                acceptPicked(mentionSel_);
                focusInput_ = true;
            } else {
                sendMessage();
            }
        }

        // controls row, placed by hand so it occupies exactly controlsHeight and the
        // icon lines up with the text's inset above it
        const float rowY = ImGui::GetCursorPosY();
        ImGui::SetCursorPos(ImVec2(ImGui::GetCursorPosX() + INPUT_FRAME_PAD_X,
                                   rowY + (controlsHeight - ImGui::GetTextLineHeight()) * 0.5f));
        ImGui::TextColored(colors.mutedForeground, ICON_FA_WAND_MAGIC_SPARKLES);

        const float sendBtnWidth = controlsHeight;
        ImGui::SetCursorPos(ImVec2(ImGui::GetWindowContentRegionMax().x - sendBtnWidth, rowY));

        if (isBusy()) {
            if (imshell::IconButton(ICON_FA_STOP, imshell::ButtonVariant::Destructive,
                                   ImVec2(sendBtnWidth, controlsHeight))) {
                if (acp_) {
                    acp_->cancelTurn();
                    pendingPromptBlocks_ = json::array();
                }
                apiChat_->cancelAsyncPrompt();
                apiClient_->cancel();
            }
        } else {
            if (imshell::IconButton(ICON_FA_ARROW_UP, imshell::ButtonVariant::Primary,
                                   ImVec2(sendBtnWidth, controlsHeight))) {
                sendMessage();
            }
        }
        ImGui::PopStyleVar(); // ItemSpacing, held through the row gap
    }
    ImGui::EndChild();

    ImGui::PopStyleVar(3); // ChildRounding, ChildBorderSize, WindowPadding
    ImGui::PopStyleColor(2);

    renderMentionPopupAt(boxMin.x, boxMin.y - Theme::Spacing::S, boxWidth);
}
