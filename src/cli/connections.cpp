#include "cli/connections.hpp"

#include "app_state.hpp"
#include "database/connection_url.hpp"
#include "database/s3.hpp"
#include "license/license_manager.hpp"
#include <algorithm>
#include <dearsql/factory.hpp>
#include <filesystem>
#include <format>

namespace {
    // names resolve case-insensitively, so PROD next to prod would open the wrong one
    std::string lower(std::string s) {
        std::ranges::transform(s, s.begin(), [](unsigned char c) { return std::tolower(c); });
        return s;
    }
} // namespace

CliConnections::~CliConnections() {
    for (auto& e : entries_) {
        if (e->conn)
            e->conn->close();
    }
}

bool CliConnections::loadSaved(std::string& error) {
    AppState state;
    if (!state.initialize()) {
        error = "could not read ~/.dearsql/connections.db";
        return false;
    }
    std::lock_guard lock(mutex_);
    for (auto& saved : state.getSavedConnections()) {
        if (saved.connectionInfo.type == DatabaseType::S3) {
            if (std::ranges::any_of(
                    s3_, [&](const auto& s) { return s.name == saved.connectionInfo.name; }))
                continue; // re-read: already listed
            s3_.push_back(std::move(saved.connectionInfo));
            continue;
        }
        if (find(saved.connectionInfo.name))
            continue;
        auto e = std::make_unique<Entry>();
        e->info = std::move(saved.connectionInfo);
        e->saved = true;
        entries_.push_back(std::move(e));
    }
    return true;
}

std::string CliConnections::add(const std::string& spec, std::string& error) {
    std::lock_guard lock(mutex_);
    if (auto* e = find(spec))
        return e->info.name;

    DatabaseConnectionInfo info;
    if (looksLikeConnectionUrl(spec)) {
        auto parsed = parseConnectionUrl(spec);
        if (!parsed.ok) {
            error = parsed.error;
            return "";
        }
        info = std::move(parsed.info);
        // sqlite://relative.db: pin it to this folder, it may be saved
        if (!info.path.empty() && info.path != ":memory:")
            info.path = std::filesystem::absolute(info.path).string();
        if (info.name.empty()) {
            info.name = info.host.empty()
                            ? spec
                            : info.host + (info.database.empty() ? "" : "/" + info.database);
            if (info.ssh.enabled && !info.host.empty()) // not the same host:port reached directly
                info.name += " via " + info.ssh.host;
        }
    } else if (std::filesystem::exists(spec)) {
        const auto ext = std::filesystem::path(spec).extension().string();
        info.type = (ext == ".duckdb" || ext == ".ddb" || dearsql::isCsvPath(spec))
                        ? DatabaseType::DUCKDB
                        : DatabaseType::SQLITE;
        info.readOnly = dearsql::isXlsxPath(spec); // a workbook is queried, never written
        info.path = std::filesystem::absolute(spec).string();
        info.name = std::filesystem::path(spec).filename().string();
    } else {
        error = "'" + redactConnectionUrl(spec) + "' is not a saved connection, a connection URL, or a file";
        return "";
    }
    // a url or file already saved: use the saved one (its name, its ssh settings). tls
    // must match too, or a url asking for verify-full could end up on a weaker saved one
    for (auto& s : entries_) {
        const auto& o = s->info;
        // a url naming its own tunnel only matches a saved one through the same bastion:
        // the same host:port can be a different database behind another one
        const bool sameTunnel = !info.ssh.enabled ||
                                (o.ssh.enabled && o.ssh.host == info.ssh.host &&
                                 o.ssh.port == info.ssh.port && o.ssh.username == info.ssh.username);
        // credentials the url gives must match: a rotated password or key is a new entry,
        // tried as given and then saved over the old one
        const auto same = [](const std::string& given, const std::string& saved) {
            return given.empty() || given == saved;
        };
        const bool sameCreds = same(info.password, o.password) &&
                               (!info.ssh.enabled || (same(info.ssh.password, o.ssh.password) &&
                                                      same(info.ssh.privateKeyPath,
                                                           o.ssh.privateKeyPath)));
        if (s->saved && sameTunnel && sameCreds && o.type == info.type &&
            o.sslmode == info.sslmode &&
            o.sslCACertPath == info.sslCACertPath &&
            (info.path.empty() ? o.host == info.host && o.port == info.port &&
                                     o.database == info.database && o.username == info.username
                               : o.path == info.path))
            return o.name;
    }
    // e.g. a rotated password: lookups by name must reach this entry, not the saved one
    const auto taken = [&](const std::string& n) {
        return std::ranges::any_of(entries_,
                                   [&](const auto& s) { return lower(s->info.name) == lower(n); });
    };
    if (taken(info.name)) {
        const std::string base = info.name;
        for (int i = 2; taken(info.name); ++i)
            info.name = std::format("{} #{}", base, i);
    }
    auto e = std::make_unique<Entry>();
    e->info = std::move(info);
    e->spec = spec;
    entries_.push_back(std::move(e));
    return entries_.back()->info.name;
}

std::vector<CliConnections::Entry*> CliConnections::entries() {
    std::lock_guard lock(mutex_);
    std::vector<Entry*> out;
    for (auto& e : entries_)
        out.push_back(e.get());
    return out;
}

CliConnections::Entry* CliConnections::find(const std::string& name) {
    std::lock_guard lock(mutex_);
    for (auto& e : entries_) {
        if (e->info.name == name || (!e->spec.empty() && e->spec == name))
            return e.get();
    }
    return nullptr;
}

std::string CliConnections::open(const std::string& name) {
    std::lock_guard lock(mutex_);
    auto* e = find(name);
    if (!e)
        return "no connection named '" + name + "'";
    if (e->conn)
        return "";

    dearsql::ConnectionInfo info = e->info;
    if (e->info.ssh.enabled) {
        e->tunnel = std::make_unique<SSHTunnel>();
        auto [ok, err] = e->tunnel->start(e->info.ssh, e->info.host, e->info.port);
        if (!ok)
            return "ssh tunnel: " + err;
        info.host = "127.0.0.1";
        info.port = e->tunnel->localPort();
    }
    auto conn = dearsql::makeConnection(info);
    if (!conn)
        return "unsupported database type";
    if (auto [ok, err] = conn->open(); !ok) {
        e->tunnel.reset();
        return err;
    }
    e->conn = std::move(conn);
    return "";
}

std::shared_ptr<dearsql::IConnection> CliConnections::connection(const std::string& name) {
    std::lock_guard lock(mutex_);
    auto* e = find(name);
    return e ? e->conn : nullptr;
}

std::shared_ptr<const S3Client> CliConnections::s3(const std::string& name) {
    std::lock_guard lock(mutex_);
    for (const auto& info : s3_) {
        if (info.name != name)
            continue;
        auto& client = s3Clients_[name];
        if (!client)
            client = std::make_shared<const S3Client>(S3Database::configFor(info));
        return client;
    }
    return nullptr;
}

// points the saved connection `target` at `from`'s server, keeping its id, name and labels
std::string CliConnections::update(Entry& target, const DatabaseConnectionInfo& from,
                                   std::string& error) {
    AppState state;
    if (!state.initialize()) {
        error = "could not open ~/.dearsql/connections.db";
        return "";
    }
    for (auto saved : state.getSavedConnections()) {
        if (saved.connectionInfo.name != target.info.name ||
            saved.connectionInfo.type == DatabaseType::S3)
            continue;
        const auto keep = saved.connectionInfo;
        saved.connectionInfo = from;
        saved.connectionInfo.name = keep.name;
        saved.connectionInfo.envTag = keep.envTag;
        saved.connectionInfo.color = keep.color;
        saved.connectionInfo.readOnly = keep.readOnly;
        saved.connectionInfo.showAllDatabases = keep.showAllDatabases;
        if (!state.updateConnection(saved)) {
            error = "could not update the connection";
            return "";
        }
        // an open one still talks to the old server: the next call reopens it
        target.conn.reset();
        target.tunnel.reset();
        target.info = saved.connectionInfo;
        return "Updated '" + keep.name + "' to this connection's settings.";
    }
    error = "not saved: '" + target.info.name + "' is no longer in DearSQL";
    return "";
}

std::string CliConnections::save(const std::string& name, const std::string& saveAs,
                                 std::string& error) {
    std::lock_guard lock(mutex_);
    auto* e = find(name);
    if (!e)
        return "";
    if (e->saved) {
        if (!saveAs.empty() && saveAs != e->info.name)
            error = "already saved as '" + e->info.name + "'; rename it in DearSQL";
        return "";
    }
    if (!saveAs.empty() && saveAs != e->info.name) {
        for (const auto& other : entries_) {
            if (other.get() == e || lower(other->info.name) != lower(saveAs))
                continue;
            // only ones the cli or an agent saved: anything else is the user's to edit
            if (!other->saved || other->info.envTag != "agent") {
                error = "not saved: '" + other->info.name +
                        "' is already a connection; only ones tagged agent can be updated "
                        "from here, edit it in DearSQL";
                return "";
            }
            return update(*other, e->info, error);
        }
    }
    AppState state;
    if (!state.initialize()) {
        error = "could not open ~/.dearsql/connections.db";
        return "";
    }
    int workspace = 1;
    try {
        workspace = std::stoi(state.getSetting("current_workspace", "1"));
    } catch (const std::exception&) {
    }
    // the stored license, as LicenseManager::loadStoredLicense reads it (that needs the gui)
    const bool pro = !state.getSetting("license_key", "").empty() &&
                     state.getSetting("license_status", "") == "active";
    if (!pro && state.getConnectionsForWorkspace(workspace).size() >= kFreeConnectionLimit) {
        error = std::format("not saved: the free tier keeps {} connections", kFreeConnectionLimit);
        return "";
    }
    SavedConnection conn;
    conn.connectionInfo = e->info;
    // labelled like add_connection's: grouped in the sidebar and the agent's to manage
    if (conn.connectionInfo.envTag.empty())
        conn.connectionInfo.envTag = "agent";
    if (conn.connectionInfo.color.empty())
        conn.connectionInfo.color = "purple";
    if (!saveAs.empty())
        conn.connectionInfo.name = saveAs;
    conn.workspaceId = workspace;
    if (state.saveConnection(conn) <= 0) {
        error = "could not save the connection";
        return "";
    }
    e->saved = true;
    e->info.name = conn.connectionInfo.name;
    return "Saved as '" + e->info.name + "', so it shows in DearSQL too.";
}
