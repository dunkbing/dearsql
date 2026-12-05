#include "utils/db_mcp_server.hpp"
#include "imshell/frames.hpp"

#include <chrono>
#include <format>
#include <random>
#include <spdlog/spdlog.h>

#define CPPHTTPLIB_OPENSSL_SUPPORT
#include <httplib.h>

using json = nlohmann::json;

namespace {
    std::string makeToken() {
        static constexpr char HEX[] = "0123456789abcdef";
        std::random_device rd;
        std::uniform_int_distribution<int> dist(0, 15);
        std::string token;
        for (int i = 0; i < 32; ++i)
            token += HEX[dist(rd)];
        return token;
    }
} // namespace

DbMcpServer::DbMcpServer() = default;

DbMcpServer::~DbMcpServer() {
    stop();
}

bool DbMcpServer::start() {
    if (server_)
        return true;
    server_ = std::make_unique<httplib::Server>();
    token_ = makeToken();
    stopping_ = false;
    tools_.resume();

    server_->Post("/mcp", [this](const httplib::Request& req, httplib::Response& res) {
        // set before the listener thread starts, so reading it here needs no lock
        if (token_.empty() || req.get_header_value("Authorization") != "Bearer " + token_) {
            res.status = 401;
            return;
        }
        json rpc;
        try {
            rpc = json::parse(req.body);
        } catch (...) {
            res.status = 400;
            return;
        }
        const json reply = tools_.handle(rpc);
        if (reply.is_null()) {
            res.status = 202; // notification
            return;
        }
        res.set_content(reply.dump(), "application/json");
    });

    port_ = server_->bind_to_any_port("127.0.0.1");
    if (port_ <= 0) {
        server_.reset();
        return false;
    }
    listenOp_.setWakesFrames(false);
    listenOp_.check();
    listenOp_.start([this] { return server_->listen_after_bind(); });
    spdlog::info("DB MCP server listening on 127.0.0.1:{}", port_);
    return true;
}

void DbMcpServer::stop() {
    // release a parked connect handler, or the join below waits on it
    stopping_ = true;
    finishConnectRequest(false, "DearSQL closed the database tools.");
    {
        std::lock_guard lock(uiMutex_);
        uiRequests_.clear(); // their tools return on stopping_
    }

    if (server_) {
        // the join below waits for in-flight handlers: stop their query server-side
        // (ponytail: a backend that cannot cancel, Mongo/Redis, still runs it out)
        tools_.interrupt();
        server_->stop();
        listenOp_.wait();
        server_.reset();
        port_ = 0;
        token_.clear();
    }
}

bool DbMcpServer::isRunning() const {
    return server_ != nullptr;
}

std::string DbMcpServer::url() const {
    return port_ > 0 ? std::format("http://127.0.0.1:{}/mcp", port_) : "";
}

void DbMcpServer::setConnections(std::vector<McpConnectionInfo> connections) {
    std::lock_guard lock(stateMutex_);
    connections_ = std::move(connections);
}

void DbMcpServer::setFocus(const std::string& connection, const std::string& database) {
    std::lock_guard lock(stateMutex_);
    focus_ = {connection, database};
}

std::vector<mcp::ConnectionEntry> DbMcpServer::connections() {
    std::lock_guard lock(stateMutex_);
    std::vector<mcp::ConnectionEntry> out;
    for (const auto& c : connections_)
        out.push_back({c.name, c.type, c.connected && (c.lib || c.s3), c.tag, c.color});
    return out;
}

std::shared_ptr<dearsql::IConnection> DbMcpServer::connection(const std::string& name) {
    std::lock_guard lock(stateMutex_);
    for (const auto& c : connections_) {
        if (c.name == name)
            return c.lib;
    }
    return nullptr;
}

std::shared_ptr<const S3Client> DbMcpServer::s3(const std::string& name) {
    std::lock_guard lock(stateMutex_);
    for (const auto& c : connections_) {
        if (c.name == name)
            return c.s3;
    }
    return nullptr;
}

std::pair<std::string, std::string> DbMcpServer::focus() {
    std::lock_guard lock(stateMutex_);
    return focus_;
}

std::optional<std::string> DbMcpServer::takeConnectRequest() {
    std::lock_guard lock(connectMutex_);
    if (connectRequest_.empty() || connectTaken_)
        return std::nullopt;
    connectTaken_ = true;
    return connectRequest_;
}

void DbMcpServer::finishConnectRequest(bool ok, const std::string& message,
                                       const std::string& name) {
    {
        std::lock_guard lock(connectMutex_);
        if (!connectBusy_ || (!name.empty() && name != connectRequest_))
            return;
        connectOk_ = ok;
        connectMessage_ = message;
        connectDone_ = true;
        connectRequest_.clear();
    }
    connectCv_.notify_all();
}

// runs on the http thread: hand the request to the UI thread and wait for it
std::string DbMcpServer::connect(const std::string& name) {
    std::unique_lock lock(connectMutex_);
    if (stopping_)
        return "DearSQL closed the database tools.";
    if (connectBusy_)
        return "another connection attempt is in progress";
    connectBusy_ = true;
    connectTaken_ = false;
    connectDone_ = false;
    connectRequest_ = name;
    imshell::requestFrames(); // the ui thread performs the connect

    const bool finished = connectCv_.wait_for(lock, std::chrono::seconds(60),
                                              [this] { return connectDone_ || stopping_; });
    const bool ok = connectDone_ && connectOk_;
    const std::string message = connectDone_ ? connectMessage_
                                : finished   ? "DearSQL closed the database tools."
                                             : "timed out waiting for the connection to open";
    connectBusy_ = false;
    connectRequest_.clear();
    if (!ok)
        return message;
    // the panel republishes connections next frame; until then nothing is open yet
    lock.unlock();
    for (int i = 0; i < 50 && !this->connection(name) && !this->s3(name); ++i)
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    return "";
}

// http thread: queue for the UI thread and wait, without outliving stop()
std::pair<bool, std::string> DbMcpServer::askUi(UiRequest::Kind kind, const std::string& connection,
                                                const std::string& text, const std::string& tag,
                                                const std::string& color) {
    if (stopping_)
        return {false, "DearSQL closed the database tools."};
    auto request = std::make_shared<UiRequest>();
    request->kind = kind;
    request->connection = connection;
    request->text = text;
    request->tag = tag;
    request->color = color;
    auto reply = request->reply.get_future();
    {
        std::lock_guard lock(uiMutex_);
        uiRequests_.push_back(request);
    }
    imshell::requestFrames(); // the ui thread turns it into an approval
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::minutes(5);
    // the ui thread claims settled before it acts, so after a timeout a late click
    // does nothing, and once it has claimed it the answer is on its way
    while (reply.wait_for(std::chrono::milliseconds(200)) != std::future_status::ready) {
        const char* why = stopping_ ? "DearSQL closed the database tools."
                          : std::chrono::steady_clock::now() > deadline
                              ? "the user did not answer within 5 minutes"
                              : nullptr;
        if (why && !request->settled.exchange(true))
            return {false, why};
    }
    try {
        return reply.get();
    } catch (const std::future_error&) {
        return {false, "the chat was closed before the user answered"};
    }
}

std::shared_ptr<DbMcpServer::UiRequest> DbMcpServer::takeUiRequest() {
    std::lock_guard lock(uiMutex_);
    if (uiRequests_.empty())
        return nullptr;
    auto request = std::move(uiRequests_.front());
    uiRequests_.pop_front();
    return request;
}

std::string DbMcpServer::approveWrite(const std::string& connection, const std::string& sql) {
    auto [ok, why] = askUi(UiRequest::Kind::Write, connection, sql);
    return ok ? "" : why;
}

std::string DbMcpServer::saveConnection(const std::string& spec, const std::string& name, const std::string& tag,
                                        const std::string& color, std::string& error) {
    auto [ok, result] = askUi(UiRequest::Kind::SaveConnection, spec, name, tag, color);
    if (!ok)
        error = result;
    return ok ? result : "";
}

std::string DbMcpServer::updateConnection(const std::string& name, const std::string& newName,
                                          const std::string& tag, const std::string& color) {
    auto [ok, why] = askUi(UiRequest::Kind::UpdateConnection, name, newName, tag, color);
    return ok ? "" : why;
}

std::string DbMcpServer::removeConnection(const std::string& name) {
    auto [ok, why] = askUi(UiRequest::Kind::RemoveConnection, name, "");
    return ok ? "" : why;
}
