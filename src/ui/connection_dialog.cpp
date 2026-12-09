#include "ui/connection_dialog.hpp"
#include "IconsFontAwesome6.h"
#include "app_state.hpp"
#include "application.hpp"
#include "database/connection_url.hpp"
#include "database/ddl_utils.hpp"
#include "database/file_database.hpp"
#include "database/ssh_config_parser.hpp"
#include "database/ssl_config.hpp"
#include "imgui.h"
#include "imshell/button.hpp"
#include "imshell/menu.hpp"
#include "imshell/select.hpp"
#include "imshell/spinner.hpp"
#include "license/license_manager.hpp"
#include "themes.hpp"
#include "ui/env_tag.hpp"
#include "utils/file_dialog.hpp"
#include "utils/texture_manager.hpp"
#include <cfloat>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <format>
#include <iterator>
#include <unordered_set>

namespace {
    constexpr const char* kPopupId = "###connection_dialog";
    // shown in place of the real password in the url field
    constexpr const char* kPasswordMask = "****";
    constexpr float kDialogWidth = 500.0f;
    constexpr float kLabelColumnW = 110.0f;
    constexpr float kButtonW = 90.0f;

    // popup index == DatabaseType enum value
    constexpr const char* kTypeLabels[] = {"SQLite",      "PostgreSQL", "MySQL",   "MariaDB",
                                           "Redis",       "MongoDB",    "MSSQL",   "Oracle",
                                           "Redshift",    "Cassandra",  "DuckDB",  "TiDB",
                                           "CockroachDB", "S3 Storage", "ScyllaDB"};
    constexpr int kTypeCount = sizeof(kTypeLabels) / sizeof(kTypeLabels[0]);

    // the library leaves out backends whose driver it lacks (the ipad build has no postgres...)
    bool typeAvailable(DatabaseType type) {
        switch (type) {
#ifndef DEARSQL_HAS_POSTGRES
        case DatabaseType::POSTGRESQL:
        case DatabaseType::REDSHIFT:
        case DatabaseType::COCKROACHDB:
#endif
#ifndef DEARSQL_HAS_MONGODB
        case DatabaseType::MONGODB:
#endif
#ifndef DEARSQL_HAS_MSSQL
        case DatabaseType::MSSQL:
#endif
#ifndef DEARSQL_HAS_ORACLE
        case DatabaseType::ORACLE:
#endif
#ifndef DEARSQL_HAS_CASSANDRA
        case DatabaseType::CASSANDRA:
        case DatabaseType::SCYLLADB:
#endif
#ifndef DEARSQL_HAS_DUCKDB
        case DatabaseType::DUCKDB:
#endif
            return false;
        default:
            return true;
        }
    }

    void copyToBuf(char* dst, size_t dstSize, const std::string& src) {
        std::strncpy(dst, src.c_str(), dstSize - 1);
        dst[dstSize - 1] = '\0';
    }

    int parsePort(const char* buf, int fallback) {
        int port = std::atoi(buf);
        if (port <= 0 || port > 65535)
            return fallback;
        return port;
    }

    void fieldLabel(const char* text) {
        const auto& colors = Application::getInstance().getCurrentColors();
        ImGui::AlignTextToFramePadding();
        ImGui::TextColored(colors.mutedForeground, "%s", text);
        ImGui::SameLine(kLabelColumnW);
    }

    // ring around the swatch just submitted, so the current choice is visible
    // without moving the swatches around
    void drawSwatchSelection(bool selected) {
        if (!selected)
            return;
        const auto& colors = Application::getInstance().getCurrentColors();
        ImGui::GetWindowDrawList()->AddRect(ImGui::GetItemRectMin(), ImGui::GetItemRectMax(),
                                            ImGui::GetColorU32(colors.foreground),
                                            ImGui::GetStyle().FrameRounding, 0, 2.0f);
    }

    // Tags already in use, deduplicated case-insensitively, keeping the first
    // spelling seen — the same rule the sidebar groups by.
    //
    // Only ever called when the dialog opens. getSavedConnections derives a key
    // and decrypts credentials for every row, which costs tens of milliseconds
    // per connection; calling it from the render path would drag the dialog to a
    // crawl and flood the log.
    std::vector<std::string> collectExistingTags() {
        std::vector<std::string> tags;
        std::unordered_set<std::string> seen;
        const AppState* state = Application::getInstance().getAppState();
        if (!state) {
            return tags;
        }
        for (const std::string& tag : state->getEnvTags()) { // no decrypt: show() runs on a tap
            if (tag.empty()) {
                continue;
            }
            if (seen.insert(env_tag::groupKey(tag)).second) {
                tags.push_back(tag);
            }
        }
        return tags;
    }

    bool shouldShowCACertField(DatabaseType type, SslMode mode) {
        if (sslModeNeedsCACert(mode))
            return true;
        return dearsql::isMySQLFamily(type) && mode == SslMode::Require;
    }

    bool sslModesMatchForType(DatabaseType type, SslMode lhs, SslMode rhs) {
        if (lhs == rhs)
            return true;
        const bool mysqlFamily = dearsql::isMySQLFamily(type);
        if (!mysqlFamily)
            return false;
        const bool lhsVerifiesIdentity =
            lhs == SslMode::VerifyFull || lhs == SslMode::VerifyIdentity;
        const bool rhsVerifiesIdentity =
            rhs == SslMode::VerifyFull || rhs == SslMode::VerifyIdentity;
        return lhsVerifiesIdentity && rhsVerifiesIdentity;
    }

    int sslIndexForMode(DatabaseType type, SslMode mode) {
        auto cfg = getSslConfig(type);
        for (int i = 0; i < cfg.count; i++) {
            if (sslModesMatchForType(type, mode, cfg.values[i]))
                return i;
        }
        return cfg.defaultIdx;
    }
} // namespace

ConnectionDialog& ConnectionDialog::instance() {
    static ConnectionDialog dialog;
    return dialog;
}

void ConnectionDialog::show(Application* app) {
    if (open_)
        return;
    app_ = app;
    editingDb_.reset();
    editingConnectionId_ = -1;
    resetForm();
    knownTags_ = collectExistingTags();
    open_ = true;
    pendingOpen_ = true;
}

void ConnectionDialog::showEdit(Application* app, std::shared_ptr<DatabaseInterface> db) {
    if (open_ || !db)
        return;
    app_ = app;
    editingDb_ = db;
    editingConnectionId_ = db->getConnectionId();
    resetForm();
    populateForm(db->savedConnectionInfo());
    knownTags_ = collectExistingTags();
    open_ = true;
    pendingOpen_ = true;
}

void ConnectionDialog::resetForm() {
    typeIdx_ = 0;
    connectByIdx_ = 0;
    copyToBuf(nameBuf_, sizeof(nameBuf_), "Untitled connection");
    colorIdx_ = -1;
    envTagBuf_[0] = '\0';
    urlBuf_[0] = '\0';
    urlError_.clear();
    sqlitePathBuf_[0] = '\0';
    copyToBuf(hostBuf_, sizeof(hostBuf_), "localhost");
    copyToBuf(portBuf_, sizeof(portBuf_), "5432");
    databaseBuf_[0] = '\0';
    sslModeIdx_ = getSslConfig(DatabaseType::SQLITE).defaultIdx;
    sslCACertPathBuf_[0] = '\0';
    authIdx_ = 0;
    usernameBuf_[0] = '\0';
    passwordBuf_[0] = '\0';
    showAllDbs_ = false;
    readOnly_ = false;
    sshEnabled_ = false;
    sshHostBuf_[0] = '\0';
    copyToBuf(sshPortBuf_, sizeof(sshPortBuf_), "22");
    sshUsernameBuf_[0] = '\0';
    sshAuthIdx_ = 0;
    sshPasswordBuf_[0] = '\0';
    sshKeyPathBuf_[0] = '\0';
    statusText_.clear();
    statusIsError_ = false;
    closeRequested_ = false;
    cancelled_ = false;
    installingOracle_ = false;
}

void ConnectionDialog::applyTypeDefaults(DatabaseType type) {
    switch (type) {
    case DatabaseType::SQLITE:
    case DatabaseType::DUCKDB:
        break;
    case DatabaseType::POSTGRESQL:
        copyToBuf(portBuf_, sizeof(portBuf_), "5432");
        authIdx_ = 0;
        break;
    case DatabaseType::MYSQL:
    case DatabaseType::MARIADB:
        copyToBuf(portBuf_, sizeof(portBuf_), "3306");
        authIdx_ = 0;
        break;
    case DatabaseType::MONGODB:
        copyToBuf(portBuf_, sizeof(portBuf_), "27017");
        authIdx_ = 1;
        break;
    case DatabaseType::REDIS:
        copyToBuf(portBuf_, sizeof(portBuf_), "6379");
        authIdx_ = 1;
        break;
    case DatabaseType::MSSQL:
        copyToBuf(portBuf_, sizeof(portBuf_), "1433");
        authIdx_ = 0;
        break;
    case DatabaseType::ORACLE:
        copyToBuf(portBuf_, sizeof(portBuf_), "1521");
        authIdx_ = 0;
        break;
    case DatabaseType::REDSHIFT:
        copyToBuf(portBuf_, sizeof(portBuf_), "5439");
        authIdx_ = 0;
        break;
    case DatabaseType::TIDB:
        copyToBuf(portBuf_, sizeof(portBuf_), "4000");
        authIdx_ = 0;
        break;
    case DatabaseType::COCKROACHDB:
        copyToBuf(portBuf_, sizeof(portBuf_), "26257");
        authIdx_ = 0;
        break;
    case DatabaseType::CASSANDRA:
    case DatabaseType::SCYLLADB:
        copyToBuf(portBuf_, sizeof(portBuf_), "9042");
        authIdx_ = 1;
        break;
    case DatabaseType::S3:
        copyToBuf(portBuf_, sizeof(portBuf_), "443");
        if (std::strcmp(hostBuf_, "localhost") == 0)
            hostBuf_[0] = '\0'; // empty = aws
        authIdx_ = 0;
        break;
    }
    sslModeIdx_ = getSslConfig(type).defaultIdx;
    setStatus("", false);
}

void ConnectionDialog::populateForm(const DatabaseConnectionInfo& info) {
    typeIdx_ = static_cast<int>(info.type);
    copyToBuf(nameBuf_, sizeof(nameBuf_), info.name);
    readOnly_ = info.readOnly; // applies to file databases too, so set it before the early return

    colorIdx_ = -1;
    for (int i = 0; i < static_cast<int>(std::size(themes::kConnectionColors)); ++i) {
        if (info.color == themes::kConnectionColors[i].key) {
            colorIdx_ = i;
            break;
        }
    }
    copyToBuf(envTagBuf_, sizeof(envTagBuf_), info.envTag);

    if (isFileDatabase(info.type)) {
        copyToBuf(sqlitePathBuf_, sizeof(sqlitePathBuf_), info.path);
        return;
    }

    copyToBuf(hostBuf_, sizeof(hostBuf_), info.host);
    if (info.port > 0)
        copyToBuf(portBuf_, sizeof(portBuf_), std::to_string(info.port));
    copyToBuf(databaseBuf_, sizeof(databaseBuf_), info.database);
    showAllDbs_ = info.showAllDatabases;

    if (!info.username.empty() || !info.password.empty()) {
        authIdx_ = 0;
        copyToBuf(usernameBuf_, sizeof(usernameBuf_), info.username);
        copyToBuf(passwordBuf_, sizeof(passwordBuf_), info.password);
    } else {
        authIdx_ = 1;
        usernameBuf_[0] = '\0';
        passwordBuf_[0] = '\0';
    }

    sslModeIdx_ = sslIndexForMode(info.type, info.sslmode);
    copyToBuf(sslCACertPathBuf_, sizeof(sslCACertPathBuf_), info.sslCACertPath);

    if (info.ssh.enabled) {
        sshEnabled_ = true;
        copyToBuf(sshHostBuf_, sizeof(sshHostBuf_), info.ssh.host);
        copyToBuf(sshPortBuf_, sizeof(sshPortBuf_), std::to_string(info.ssh.port));
        copyToBuf(sshUsernameBuf_, sizeof(sshUsernameBuf_), info.ssh.username);
        if (info.ssh.authMethod == SSHAuthMethod::PrivateKey) {
            sshAuthIdx_ = 1;
            copyToBuf(sshKeyPathBuf_, sizeof(sshKeyPathBuf_), info.ssh.privateKeyPath);
        } else {
            sshAuthIdx_ = 0;
        }
        // password auth password or key passphrase, depending on method
        copyToBuf(sshPasswordBuf_, sizeof(sshPasswordBuf_), info.ssh.password);
    }

    rebuildUrlFromForm();
}

DatabaseConnectionInfo ConnectionDialog::snapshotForm() const {
    DatabaseConnectionInfo info;
    info.type = selectedType();
    info.name = nameBuf_;
    info.readOnly = readOnly_; // set before the file-database early return
    info.color = colorIdx_ >= 0 ? themes::kConnectionColors[colorIdx_].key : "";
    info.envTag = ddl_utils::trim(envTagBuf_);
    if (isFileDatabase(info.type)) {
        info.path = sqlitePathBuf_;
        return info;
    }
    info.host = hostBuf_;
    info.port = std::atoi(portBuf_);
    info.database = databaseBuf_;
    if (authIdx_ == 0) {
        info.username = usernameBuf_;
        info.password = passwordBuf_;
    }
    auto cfg = getSslConfig(info.type);
    if (sslModeIdx_ >= 0 && sslModeIdx_ < cfg.count)
        info.sslmode = cfg.values[sslModeIdx_];
    info.sslCACertPath = sslCACertPathBuf_;
    info.showAllDatabases = showAllDbs_;
    info.readOnly = readOnly_;

    info.ssh.enabled = sshEnabled_;
    if (sshEnabled_) {
        info.ssh.host = sshHostBuf_;
        info.ssh.port = parsePort(sshPortBuf_, 22);
        info.ssh.username = sshUsernameBuf_;
        info.ssh.authMethod =
            (sshAuthIdx_ == 0) ? SSHAuthMethod::Password : SSHAuthMethod::PrivateKey;
        info.ssh.password = sshPasswordBuf_; // password or key passphrase
        if (info.ssh.authMethod == SSHAuthMethod::PrivateKey)
            info.ssh.privateKeyPath = sshKeyPathBuf_;
    }
    return info;
}

void ConnectionDialog::rebuildUrlFromForm() {
    DatabaseConnectionInfo info = snapshotForm();
    // never show the real password in the url field
    if (!info.password.empty())
        info.password = kPasswordMask;
    copyToBuf(urlBuf_, sizeof(urlBuf_), buildConnectionUrl(info));
    urlError_.clear();
}

void ConnectionDialog::applyUrlToForm() {
    if (urlBuf_[0] == '\0') {
        urlError_.clear();
        return;
    }
    auto result = parseConnectionUrl(urlBuf_);
    if (!result.ok) {
        urlError_ = "Error: " + result.error;
        return;
    }
    urlError_.clear();

    const auto& info = result.info;
    typeIdx_ = static_cast<int>(info.type);
    applyTypeDefaults(info.type);

    if (isFileDatabase(info.type)) {
        copyToBuf(sqlitePathBuf_, sizeof(sqlitePathBuf_), info.path);
        return;
    }

    copyToBuf(hostBuf_, sizeof(hostBuf_), info.host);
    if (info.port > 0)
        copyToBuf(portBuf_, sizeof(portBuf_), std::to_string(info.port));
    copyToBuf(databaseBuf_, sizeof(databaseBuf_), info.database);

    // the mask placeholder means "unchanged" — keep the form's password
    const std::string password =
        (info.password == kPasswordMask) ? std::string(passwordBuf_) : info.password;

    if (!info.username.empty() || !password.empty()) {
        authIdx_ = 0;
        copyToBuf(usernameBuf_, sizeof(usernameBuf_), info.username);
        copyToBuf(passwordBuf_, sizeof(passwordBuf_), password);
    } else {
        authIdx_ = 1;
        usernameBuf_[0] = '\0';
        passwordBuf_[0] = '\0';
    }

    sslModeIdx_ = sslIndexForMode(info.type, info.sslmode);
    copyToBuf(sslCACertPathBuf_, sizeof(sslCACertPathBuf_), info.sslCACertPath);

    // the url never carries the form's ssh, so only a pasted ?dearsql_ssh= changes it
    if (info.ssh.enabled) {
        sshEnabled_ = true;
        copyToBuf(sshHostBuf_, sizeof(sshHostBuf_), info.ssh.host);
        copyToBuf(sshPortBuf_, sizeof(sshPortBuf_), std::to_string(info.ssh.port));
        copyToBuf(sshUsernameBuf_, sizeof(sshUsernameBuf_), info.ssh.username);
        sshAuthIdx_ = info.ssh.authMethod == SSHAuthMethod::PrivateKey ? 1 : 0;
        copyToBuf(sshKeyPathBuf_, sizeof(sshKeyPathBuf_), info.ssh.privateKeyPath);
        copyToBuf(sshPasswordBuf_, sizeof(sshPasswordBuf_), info.ssh.password);
    }
}

void ConnectionDialog::setStatus(const std::string& text, bool isError) {
    statusText_ = text;
    statusIsError_ = isError;
}

// MARK: - Connect

void ConnectionDialog::startConnect() {
    if (nameBuf_[0] == '\0') {
        setStatus("Please enter a connection name", true);
        return;
    }

    if (editingConnectionId_ == -1 && app_ && !app_->canAddConnection()) {
        setStatus(std::format("Connection limit reached (free tier: {}). Activate a license to "
                              "add more.",
                              kFreeConnectionLimit),
                  true);
        return;
    }

    DatabaseType type = selectedType();

    if (isFileDatabase(type)) {
        connectFileDatabase();
        return;
    }

    // auth/ssh validation before kicking off anything async
    bool authEnabled = (authIdx_ == 0);
    if (authEnabled && usernameBuf_[0] == '\0' && type != DatabaseType::MONGODB &&
        type != DatabaseType::REDIS) {
        setStatus(type == DatabaseType::S3 ? "Please enter an access key"
                                           : "Please enter a username",
                  true);
        return;
    }
    if (sshEnabled_) {
        if (sshHostBuf_[0] == '\0') {
            setStatus("Please enter an SSH host", true);
            return;
        }
        // a ~/.ssh/config alias may supply these; the tunnel fills them in
        // read only when a field is blank: it is file io on the ui thread
        SSHHostEntry alias;
        if (sshUsernameBuf_[0] == '\0' || (sshAuthIdx_ == 1 && sshKeyPathBuf_[0] == '\0')) {
            for (auto& e : parseSSHConfig()) {
                if (e.alias == sshHostBuf_) {
                    alias = std::move(e);
                    break;
                }
            }
        }
        if (sshUsernameBuf_[0] == '\0' && alias.user.empty()) {
            setStatus("Please enter an SSH username", true);
            return;
        }
        if (sshAuthIdx_ == 1 && sshKeyPathBuf_[0] == '\0' && alias.identityFile.empty()) {
            setStatus("Please select an SSH private key file", true);
            return;
        }
    }

    if (type == DatabaseType::ORACLE && !OracleClientInstaller::isInstalled() &&
        !oracleInstaller_.isRunning()) {
        oracleInstaller_.startInstall();
        installingOracle_ = true;
        setStatus("Installing Oracle Instant Client...", false);
        return;
    }

    startServerConnect();
}

void ConnectionDialog::connectFileDatabase() {
    if (sqlitePathBuf_[0] == '\0') {
        setStatus("Please select a database file", true);
        return;
    }

    const DatabaseConnectionInfo info = snapshotForm();
    auto db = DatabaseFactory::createDatabase(info);
    auto [success, error] = db->connect();
    if (success) {
        handleSuccess(db, info);
        closeRequested_ = true;
    } else {
        setStatus("Failed: " + error, true);
    }
}

void ConnectionDialog::startServerConnect() {
    DatabaseConnectionInfo info = snapshotForm();
    info.port = parsePort(portBuf_, 1);

    switch (info.type) {
    case DatabaseType::POSTGRESQL:
        if (info.database.empty())
            info.database = "postgres";
        break;
    case DatabaseType::MYSQL:
    case DatabaseType::MARIADB:
    case DatabaseType::TIDB:
        // empty database is fine: connects without a default schema (#19)
        break;
    case DatabaseType::MSSQL:
        if (info.database.empty())
            info.database = "master";
        break;
    case DatabaseType::COCKROACHDB:
        if (info.database.empty())
            info.database = "defaultdb";
        break;
    case DatabaseType::REDSHIFT:
        if (info.database.empty())
            info.database = "dev";
        break;
    default:
        break;
    }

    cancelled_ = false;
    setStatus("Connecting...", false);

    connectOp_.start([info]() {
        ConnectResult result;
        result.info = info;
        result.db = DatabaseFactory::createDatabase(info);
        if (!result.db) {
            result.error = "Failed to create database connection";
            return result;
        }
        auto [success, error] = result.db->connect();
        result.success = success;
        result.error = error;
        return result;
    });
}

void ConnectionDialog::pollConnect() {
    connectOp_.check([this](ConnectResult result) {
        if (cancelled_) {
            // dialog was dismissed mid-connect — discard
            if (result.success && result.db)
                result.db->disconnect();
            return;
        }
        if (result.success) {
            handleSuccess(result.db, result.info);
            closeRequested_ = true;
        } else {
            setStatus("Failed: " + result.error, true);
        }
    });
}

void ConnectionDialog::pollOracleInstall() {
    if (!installingOracle_)
        return;

    oracleInstaller_.checkStatus();
    if (oracleInstaller_.isRunning()) {
        setStatus(oracleInstaller_.getStatusMessage(), false);
        return;
    }

    installingOracle_ = false;
    if (oracleInstaller_.getStatus() == OracleClientInstaller::Status::Done) {
        startServerConnect();
    } else {
        setStatus(oracleInstaller_.getError(), true);
    }
}

void ConnectionDialog::handleSuccess(const std::shared_ptr<DatabaseInterface>& db,
                                     const DatabaseConnectionInfo& info) {
    if (!app_)
        return;

    if (editingConnectionId_ != -1 && editingDb_) {
        SavedConnection conn;
        conn.id = editingConnectionId_;
        conn.connectionInfo = info;
        conn.workspaceId = app_->getCurrentWorkspaceId();
        app_->getAppState()->updateConnection(conn);

        db->setConnectionId(editingConnectionId_);
        auto& dbs = app_->getDatabases();
        for (size_t i = 0; i < dbs.size(); i++) {
            if (dbs[i] == editingDb_) {
                // tabs hold raw pointers into the old connection, which dies here
                if (auto* tabs = app_->getTabManager())
                    tabs->closeTabsForDatabase(dbs[i].get());
                dbs[i]->disconnect();
                dbs[i] = db;
                break;
            }
        }
    } else {
        SavedConnection conn;
        conn.connectionInfo = info;
        conn.workspaceId = app_->getCurrentWorkspaceId();
        int newId = app_->saveConnection(conn);
        if (newId > 0)
            db->setConnectionId(newId);
        app_->addDatabase(db);
    }
}

void ConnectionDialog::finishClose(bool cancelled) {
    if (cancelled) {
        cancelled_ = true;
        if (installingOracle_ || oracleInstaller_.isRunning())
            oracleInstaller_.cancel();
    }
    installingOracle_ = false;
    open_ = false;
    pendingOpen_ = false;
    closeRequested_ = false;
    editingDb_.reset();
}

// MARK: - Render

void ConnectionDialog::render() {
    // keep polling even after the dialog closed so a cancelled connect's
    // result gets discarded instead of leaking a live connection
    pollConnect();

    if (!open_)
        return;

    pollOracleInstall();

    const bool editing = (editingConnectionId_ != -1);
    const std::string title =
        std::string(editing ? "Edit Connection" : "Connect to Database") + kPopupId;

    if (pendingOpen_) {
        ImGui::OpenPopup(title.c_str());
        pendingOpen_ = false;
    }

    // pin the top edge ~5% below the viewport top — the dialog grows
    // downward when a taller db type is picked (or ssh tunnel is expanded),
    // so anchoring the top high keeps the whole form on screen
    const ImGuiViewport* viewport = ImGui::GetMainViewport();
    ImVec2 pos(viewport->GetWorkCenter().x, viewport->WorkPos.y + viewport->WorkSize.y * 0.05f);
    ImGui::SetNextWindowPos(pos, ImGuiCond_Appearing, ImVec2(0.5f, 0.0f));
    const ImVec2 room = imshell::DialogRoom();
    const float width = std::min(kDialogWidth, room.x);
    ImGui::SetNextWindowSizeConstraints(ImVec2(width, 0.0f),
                                        ImVec2(width, room.y - viewport->WorkSize.y * 0.05f));

    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 1.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, Theme::Radius::Md);
    ImGui::PushStyleColor(ImGuiCol_Border, Application::getInstance().getCurrentColors().border);

    bool stayOpen = true;
    if (!ImGui::BeginPopupModal(title.c_str(), &stayOpen,
                                ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoResize)) {
        ImGui::PopStyleColor();
        ImGui::PopStyleVar(2);
        // closed externally (e.g. escape)
        finishClose(true);
        return;
    }

    if (closeRequested_ || !stayOpen) {
        finishClose(!closeRequested_);
        ImGui::CloseCurrentPopup();
        ImGui::EndPopup();
        ImGui::PopStyleColor();
        ImGui::PopStyleVar(2);
        return;
    }

    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(Theme::Spacing::M, Theme::Spacing::M));

    const bool busy = isBusy();
    bool formChanged = false;

    ImGui::BeginDisabled(busy);

    fieldLabel("Name");
    ImGui::SetNextItemWidth(-FLT_MIN);
    ImGui::InputTextWithHint("##conn_name", "Connection name", nameBuf_, sizeof(nameBuf_));

    renderAppearanceRow();

    renderTypeRow();

    // s3 has no url form
    if (!isFileDatabase(selectedType()) && selectedType() != DatabaseType::S3) {
        fieldLabel("Connect by");
        ImGui::RadioButton("Host##connect_by", &connectByIdx_, 0);
        ImGui::SameLine();
        ImGui::RadioButton("URL##connect_by", &connectByIdx_, 1);

        renderUrlRow();
    }

    ImGui::Separator();

    if (isFileDatabase(selectedType())) {
        renderSqliteFields(formChanged);
    } else {
        renderServerFields(formChanged);
        // ssh forwarding would break the bucket host names of virtual-hosted addressing
        if (selectedType() != DatabaseType::S3)
            renderSshFields(formChanged);
    }

    ImGui::Separator();
    ImGui::SetCursorPosX(kLabelColumnW);
    ImGui::Checkbox("Read-only connection##conn", &readOnly_);
    if (ImGui::IsItemHovered()) {
        ImGui::SetTooltip("Blocks writes from the SQL editor and makes table data read-only.\n"
                          "Guards against slips; it does not change server permissions.");
    }

    ImGui::EndDisabled();

    if (formChanged || std::exchange(pickedFile_, false))
        rebuildUrlFromForm();

    ImGui::Separator();
    renderStatusRow();

    bool connectClicked = renderButtons();

    ImGui::PopStyleVar();

    if (connectClicked && !busy)
        startConnect();

    ImGui::EndPopup();
    ImGui::PopStyleColor();
    ImGui::PopStyleVar(2);
}

void ConnectionDialog::renderAppearanceRow() {
    const auto& colors = Application::getInstance().getCurrentColors();

    ImGui::SetCursorPosX(kLabelColumnW);

    constexpr float kSwatch = 22.0f;
    const ImGuiStyle& style = ImGui::GetStyle();

    // "none" first, then the palette, so clearing is as easy as choosing
    ImGui::PushStyleColor(ImGuiCol_Button, colors.accent);
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, imshell::Pressed(colors.accent));
    ImGui::PushStyleColor(ImGuiCol_ButtonActive, imshell::Pressed(colors.accent));
    if (ImGui::Button("##conn_color_none", ImVec2(kSwatch, kSwatch))) {
        colorIdx_ = -1;
    }
    ImGui::PopStyleColor(3);
    if (ImGui::IsItemHovered())
        ImGui::SetTooltip("No colour");
    drawSwatchSelection(colorIdx_ == -1);

    for (int i = 0; i < static_cast<int>(std::size(themes::kConnectionColors)); ++i) {
        const auto& entry = themes::kConnectionColors[i];
        const ImVec4 swatchColor = colors.hues.*entry.hue;

        ImGui::SameLine(0.0f, style.ItemSpacing.x * 0.5f);
        ImGui::PushID(i);
        ImGui::PushStyleColor(ImGuiCol_Button, swatchColor);
        ImGui::PushStyleColor(ImGuiCol_ButtonHovered, swatchColor);
        ImGui::PushStyleColor(ImGuiCol_ButtonActive, swatchColor);
        if (ImGui::Button("##conn_color", ImVec2(kSwatch, kSwatch))) {
            colorIdx_ = i;
        }
        ImGui::PopStyleColor(3);
        ImGui::PopID();
        drawSwatchSelection(colorIdx_ == i);
    }

    fieldLabel("Tag");
    ImGui::SetNextItemWidth(180.0f);
    ImGui::InputTextWithHint("##conn_env_tag", "dev, prod, …", envTagBuf_, sizeof(envTagBuf_));

    // the tag groups the sidebar, so offer the tags already in use — typing a
    // near-miss would silently create a second group
    if (!knownTags_.empty()) {
        ImGui::SameLine(0, Theme::Spacing::S);
        if (ImGui::Button(ICON_FA_CHEVRON_DOWN "##conn_env_tag_pick")) {
            ImGui::OpenPopup("##conn_env_tag_list");
        }
        if (imshell::BeginMenuPopup("##conn_env_tag_list")) {
            ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing,
                                ImVec2(Theme::Spacing::M, Theme::Spacing::M));
            for (const auto& tag : knownTags_) {
                if (ImGui::MenuItem(tag.c_str())) {
                    copyToBuf(envTagBuf_, sizeof(envTagBuf_), tag);
                }
            }
            ImGui::PopStyleVar();
            ImGui::EndPopup();
        }
    }
}

void ConnectionDialog::renderTypeRow() {
    fieldLabel("Type");

    ImGui::BeginDisabled(editingConnectionId_ != -1);
    ImGui::SetNextItemWidth(180.0f);
    const char* labels[kTypeCount];
    for (int i = 0; i < kTypeCount; ++i)
        labels[i] = typeAvailable(static_cast<DatabaseType>(i)) ? kTypeLabels[i] : "";
    if (imshell::Select("##conn_type", &typeIdx_, labels, kTypeCount)) {
        applyTypeDefaults(selectedType());
        rebuildUrlFromForm();
    }
    ImGui::EndDisabled();

    ImTextureID icon = TextureManager::instance().getIcon(selectedType());
    if (icon != ImTextureID{}) {
        constexpr float kIconSize = 18.0f;
        // centre the icon against the combo's frame height
        ImGui::SameLine();
        ImGui::SetCursorPosY(ImGui::GetCursorPosY() + (ImGui::GetFrameHeight() - kIconSize) * 0.5f);
        ImGui::Image(icon, ImVec2(kIconSize, kIconSize));
    }
}

void ConnectionDialog::renderUrlRow() {
    fieldLabel("URL");
    ImGui::BeginDisabled(connectByIdx_ != 1);
    ImGui::SetNextItemWidth(-FLT_MIN);
    if (ImGui::InputTextWithHint("##conn_url", "postgresql://user:password@host:5432/dbname",
                                 urlBuf_, sizeof(urlBuf_))) {
        applyUrlToForm();
    }
    ImGui::EndDisabled();
    if (!urlError_.empty()) {
        const auto& colors = Application::getInstance().getCurrentColors();
        ImGui::SetCursorPosX(kLabelColumnW);
        ImGui::PushStyleColor(ImGuiCol_Text, colors.destructive);
        ImGui::TextWrapped("%s", urlError_.c_str());
        ImGui::PopStyleColor();
    }
}

void ConnectionDialog::renderSqliteFields(bool& formChanged) {
    fieldLabel("File");
    float browseW = ImGui::CalcTextSize("Browse...").x + ImGui::GetStyle().FramePadding.x * 2;
    ImGui::SetNextItemWidth(-(browseW + Theme::Spacing::M));
    formChanged |= ImGui::InputTextWithHint("##sqlite_path", "Database file path", sqlitePathBuf_,
                                            sizeof(sqlitePathBuf_));
    ImGui::SameLine();
    if (imshell::Button("Browse...##sqlite")) {
        FileDialog::openDatabaseFile(selectedType(), [this](const std::string& path) {
            copyToBuf(sqlitePathBuf_, sizeof(sqlitePathBuf_), path);
            if (nameBuf_[0] == '\0' || std::strcmp(nameBuf_, "Untitled connection") == 0) {
                copyToBuf(nameBuf_, sizeof(nameBuf_),
                          std::filesystem::path(path).filename().string());
            }
            pickedFile_ = true;
        });
    }
}

void ConnectionDialog::renderS3Fields(bool& formChanged) {
    connectByIdx_ = 0; // no url form for s3
    authIdx_ = 0;
    sshEnabled_ = false; // not offered: tunnels break virtual-hosted bucket names

    fieldLabel("Endpoint");
    constexpr float kPortW = 70.0f;
    float portLabelW = ImGui::CalcTextSize("Port").x;
    ImGui::SetNextItemWidth(-(kPortW + portLabelW + Theme::Spacing::M * 2));
    formChanged |= ImGui::InputTextWithHint("##conn_host",
                                            "empty for AWS, or <account>.r2.cloudflarestorage.com",
                                            hostBuf_, sizeof(hostBuf_));
    ImGui::SetItemTooltip("Host of the S3 API. Leave empty for Amazon S3; for MinIO or "
                          "VersityGW use its host, e.g. localhost with port 9000 and HTTP.");
    ImGui::SameLine();
    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted("Port");
    ImGui::SameLine();
    ImGui::SetNextItemWidth(kPortW);
    formChanged |= ImGui::InputText("##conn_port", portBuf_, sizeof(portBuf_),
                                    ImGuiInputTextFlags_CharsDecimal);

    auto sslCfg = getSslConfig(DatabaseType::S3);
    if (sslModeIdx_ < 0 || sslModeIdx_ >= sslCfg.count)
        sslModeIdx_ = sslCfg.defaultIdx;
    fieldLabel("Protocol");
    ImGui::SetNextItemWidth(180.0f);
    formChanged |= imshell::Select("##conn_sslmode", &sslModeIdx_, sslCfg.labels, sslCfg.count);

    fieldLabel("Region");
    ImGui::SetNextItemWidth(180.0f);
    formChanged |= ImGui::InputTextWithHint("##conn_database", "us-east-1", databaseBuf_,
                                            sizeof(databaseBuf_));
    ImGui::SetItemTooltip("Cloudflare R2 uses 'auto'. Empty means us-east-1.");

    fieldLabel("Access Key");
    ImGui::SetNextItemWidth(-FLT_MIN);
    formChanged |= ImGui::InputTextWithHint("##conn_username", "Access key ID", usernameBuf_,
                                            sizeof(usernameBuf_));
    fieldLabel("Secret Key");
    ImGui::SetNextItemWidth(-FLT_MIN);
    formChanged |= ImGui::InputTextWithHint("##conn_password", "Secret access key", passwordBuf_,
                                            sizeof(passwordBuf_), ImGuiInputTextFlags_Password);
}

void ConnectionDialog::renderServerFields(bool& formChanged) {
    DatabaseType type = selectedType();
    if (type == DatabaseType::S3) {
        renderS3Fields(formChanged);
        return;
    }

    // url mode: the url field drives everything it can express, so lock the
    // form fields it maps to (ssh + show-all stay editable — not in the url)
    ImGui::BeginDisabled(connectByIdx_ == 1);

    // host + port on one row
    fieldLabel("Host");
    constexpr float kPortW = 70.0f;
    float portLabelW = ImGui::CalcTextSize("Port").x;
    ImGui::SetNextItemWidth(-(kPortW + portLabelW + Theme::Spacing::M * 2));
    formChanged |= ImGui::InputTextWithHint("##conn_host", "localhost", hostBuf_, sizeof(hostBuf_));
    ImGui::SameLine();
    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted("Port");
    ImGui::SameLine();
    ImGui::SetNextItemWidth(kPortW);
    formChanged |= ImGui::InputText("##conn_port", portBuf_, sizeof(portBuf_),
                                    ImGuiInputTextFlags_CharsDecimal);

    if (type != DatabaseType::REDIS) {
        fieldLabel("Database");
        ImGui::SetNextItemWidth(-FLT_MIN);
        formChanged |= ImGui::InputTextWithHint("##conn_database", "(optional)", databaseBuf_,
                                                sizeof(databaseBuf_));
        if (type == DatabaseType::POSTGRESQL) {
            ImGui::SetItemTooltip("Leave empty to use the default 'postgres' database");
        } else if (type == DatabaseType::COCKROACHDB) {
            ImGui::SetItemTooltip("Leave empty to use the default 'defaultdb' database");
        } else if (type == DatabaseType::REDSHIFT) {
            ImGui::SetItemTooltip("Leave empty to use the default 'dev' database");
        }
    }

    // ssl mode (per-backend options)
    auto sslCfg = getSslConfig(type);
    if (sslModeIdx_ < 0 || sslModeIdx_ >= sslCfg.count)
        sslModeIdx_ = sslCfg.defaultIdx;
    fieldLabel("SSL Mode");
    ImGui::SetNextItemWidth(180.0f);
    formChanged |= imshell::Select("##conn_sslmode", &sslModeIdx_, sslCfg.labels, sslCfg.count);

    if (shouldShowCACertField(type, sslCfg.values[sslModeIdx_])) {
        const bool isOracleWallet = (type == DatabaseType::ORACLE);
        fieldLabel(isOracleWallet ? "Wallet" : "CA Cert");
        float browseW = ImGui::CalcTextSize("Browse...").x + ImGui::GetStyle().FramePadding.x * 2;
        ImGui::SetNextItemWidth(-(browseW + Theme::Spacing::M));
        formChanged |= ImGui::InputTextWithHint(
            "##conn_cacert", isOracleWallet ? "/path/to/wallet" : "/path/to/ca-cert.pem",
            sslCACertPathBuf_, sizeof(sslCACertPathBuf_));
        ImGui::SameLine();
        if (imshell::Button("Browse...##cacert")) {
            // oracle wallets are directories; other backends take a cert file
            auto picked = [this](const std::string& path) {
                copyToBuf(sslCACertPathBuf_, sizeof(sslCACertPathBuf_), path);
                pickedFile_ = true;
            };
            if (!isOracleWallet)
                FileDialog::openFile(picked);
            else
                FileDialog::pickFolder(picked);
        }
    }

    fieldLabel("Auth");
    formChanged |= ImGui::RadioButton("Username & Password##auth", &authIdx_, 0);
    ImGui::SameLine();
    formChanged |= ImGui::RadioButton("None##auth", &authIdx_, 1);

    if (authIdx_ == 0) {
        fieldLabel("Username");
        float passLabelW = ImGui::CalcTextSize("Password").x;
        float fieldW =
            (ImGui::GetContentRegionAvail().x - passLabelW - Theme::Spacing::M * 2) * 0.5f;
        ImGui::SetNextItemWidth(fieldW);
        formChanged |= ImGui::InputTextWithHint("##conn_username", "Username", usernameBuf_,
                                                sizeof(usernameBuf_));
        ImGui::SameLine();
        ImGui::AlignTextToFramePadding();
        ImGui::TextUnformatted("Password");
        ImGui::SameLine();
        ImGui::SetNextItemWidth(-FLT_MIN);
        formChanged |= ImGui::InputTextWithHint("##conn_password", "Password", passwordBuf_,
                                                sizeof(passwordBuf_), ImGuiInputTextFlags_Password);
    }

    ImGui::EndDisabled();

    if (type != DatabaseType::REDIS) {
        ImGui::SetCursorPosX(kLabelColumnW);
        ImGui::Checkbox("Show all databases##conn", &showAllDbs_);
    }
}

void ConnectionDialog::renderSshFields(bool& formChanged) {
    ImGui::Separator();

    ImGui::SetCursorPosX(kLabelColumnW);
    ImGui::Checkbox("Connect via SSH tunnel##conn", &sshEnabled_);
    if (!sshEnabled_)
        return;

    fieldLabel("SSH Host");
    constexpr float kPortW = 70.0f;
    float portLabelW = ImGui::CalcTextSize("Port").x;
    ImGui::SetNextItemWidth(-(kPortW + portLabelW + Theme::Spacing::M * 2));
    formChanged |= ImGui::InputTextWithHint("##ssh_host", "SSH server hostname", sshHostBuf_,
                                            sizeof(sshHostBuf_));
    ImGui::SameLine();
    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted("Port");
    ImGui::SameLine();
    ImGui::SetNextItemWidth(kPortW);
    formChanged |= ImGui::InputText("##ssh_port", sshPortBuf_, sizeof(sshPortBuf_),
                                    ImGuiInputTextFlags_CharsDecimal);

    fieldLabel("SSH User");
    ImGui::SetNextItemWidth(-FLT_MIN);
    formChanged |= ImGui::InputTextWithHint("##ssh_user", "SSH username", sshUsernameBuf_,
                                            sizeof(sshUsernameBuf_));

    fieldLabel("SSH Auth");
    formChanged |= ImGui::RadioButton("Password##ssh_auth", &sshAuthIdx_, 0);
    ImGui::SameLine();
    formChanged |= ImGui::RadioButton("Private Key##ssh_auth", &sshAuthIdx_, 1);

    if (sshAuthIdx_ == 0) {
        fieldLabel("SSH Pass");
        ImGui::SetNextItemWidth(-FLT_MIN);
        formChanged |=
            ImGui::InputTextWithHint("##ssh_password", "SSH password", sshPasswordBuf_,
                                     sizeof(sshPasswordBuf_), ImGuiInputTextFlags_Password);
    } else {
        fieldLabel("Key File");
        float browseW = ImGui::CalcTextSize("Browse...").x + ImGui::GetStyle().FramePadding.x * 2;
        ImGui::SetNextItemWidth(-(browseW + Theme::Spacing::M));
        formChanged |= ImGui::InputTextWithHint("##ssh_key", "~/.ssh/id_rsa", sshKeyPathBuf_,
                                                sizeof(sshKeyPathBuf_));
        ImGui::SameLine();
        if (imshell::Button("Browse...##sshkey")) {
            FileDialog::openFile([this](const std::string& path) {
                copyToBuf(sshKeyPathBuf_, sizeof(sshKeyPathBuf_), path);
                pickedFile_ = true;
            });
        }

        fieldLabel("Passphrase");
        ImGui::SetNextItemWidth(-FLT_MIN);
        formChanged |= ImGui::InputTextWithHint("##ssh_passphrase", "Key passphrase (optional)",
                                                sshPasswordBuf_, sizeof(sshPasswordBuf_),
                                                ImGuiInputTextFlags_Password);
    }
}

void ConnectionDialog::renderStatusRow() {
    const auto& colors = Application::getInstance().getCurrentColors();

    if (isBusy()) {
        imshell::Spinner("##conn_spinner", 7.0f, 3, ImGui::GetColorU32(ImGuiCol_Text));
        ImGui::SameLine();
    }

    if (!statusText_.empty()) {
        ImGui::PushStyleColor(ImGuiCol_Text, statusIsError_ ? colors.destructive : colors.mutedForeground);
        ImGui::TextWrapped("%s", statusText_.c_str());
        ImGui::PopStyleColor();
    } else if (!isBusy()) {
        // keep the row height stable
        ImGui::Dummy(ImVec2(0.0f, ImGui::GetTextLineHeight()));
    }
}

bool ConnectionDialog::renderButtons() {
    const bool editing = (editingConnectionId_ != -1);

    float rightEdge = ImGui::GetCursorPosX() + ImGui::GetContentRegionAvail().x;
    ImGui::SetCursorPosX(rightEdge - kButtonW * 2 - Theme::Spacing::M);

    if (imshell::Button("Cancel##conn", imshell::ButtonVariant::Secondary, ImVec2(kButtonW, 0))) {
        finishClose(true);
        ImGui::CloseCurrentPopup();
        return false;
    }

    ImGui::SameLine();

    bool clicked = false;
    ImGui::BeginDisabled(isBusy());
    if (imshell::Button(editing ? "Update##conn" : "Connect##conn", imshell::ButtonVariant::Primary,
                       ImVec2(kButtonW, 0)))
        clicked = true;
    if (ImGui::IsKeyPressed(ImGuiKey_Enter, false) ||
        ImGui::IsKeyPressed(ImGuiKey_KeypadEnter, false))
        clicked = true;
    ImGui::EndDisabled();

    return clicked && !isBusy();
}
