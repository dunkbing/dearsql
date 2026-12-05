#pragma once

#include "database/async_helper.hpp"
#include "mcp/db_tools.hpp"
#include <atomic>
#include <condition_variable>
#include <deque>
#include <future>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

namespace httplib {
    class Server;
}

// serves the agent database tools (mcp::Server) over loopback streamable http.
// handed to ACP agents in session/new. the panel publishes connections and the
// current selection every frame; opening a connection is done by the UI thread.
struct McpConnectionInfo {
    std::string name;
    std::string type;
    bool connected = false;
    std::shared_ptr<dearsql::IConnection> lib; // null when closed
    std::shared_ptr<const S3Client> s3;        // S3 connections, null when closed
    std::string tag;   // its env tag: "agent..." when an agent added it
    std::string color;
};

class DbMcpServer : private mcp::Host {
public:
    DbMcpServer();
    ~DbMcpServer() override;

    bool start();
    void stop();
    [[nodiscard]] bool isRunning() const;
    [[nodiscard]] std::string url() const; // http://127.0.0.1:<port>/mcp

    // bearer token required on every request, regenerated per start(). the socket is
    // loopback-only but any local process could otherwise reach the database tools.
    [[nodiscard]] std::string token() const {
        return token_;
    }

    // every saved connection, so the agent can see ones that are not open yet
    void setConnections(std::vector<McpConnectionInfo> connections);
    // what the user has selected: connection name and database ("db.schema" allowed)
    void setFocus(const std::string& connection, const std::string& database);

    // connect is answered by the UI thread: opening a connection touches app state
    // and must not happen on the http listener thread. the handler blocks until
    // finishConnectRequest() reports the outcome.
    std::optional<std::string> takeConnectRequest();
    // name: the connection the result is for; a late answer for an earlier,
    // timed-out request is ignored. empty = whatever is pending (shutdown)
    void finishConnectRequest(bool ok, const std::string& message, const std::string& name = "");

    // a write to approve or a connection to save, answered on the UI thread: the
    // tool waits (5 min at most) for reply; {ok, name or reason}
    struct UiRequest {
        enum class Kind { Write, SaveConnection, UpdateConnection, RemoveConnection };
        Kind kind{};
        std::string connection; // Write, Update, Remove: the target; SaveConnection: the URL or file
        std::string text;       // Write: the sql; Save: the name asked for; Update: the new name
        std::string tag, color; // Save, Update: the label
        std::promise<std::pair<bool, std::string>> reply;
        // the answer and the timeout race for it: whoever sets it first decides
        std::atomic<bool> settled = false;
    };
    std::shared_ptr<UiRequest> takeUiRequest();

private:
    // mcp::Host
    std::vector<mcp::ConnectionEntry> connections() override;
    std::string connect(const std::string& name) override;
    std::shared_ptr<dearsql::IConnection> connection(const std::string& name) override;
    std::shared_ptr<const S3Client> s3(const std::string& name) override;
    std::pair<std::string, std::string> focus() override;
    std::string approveWrite(const std::string& connection, const std::string& sql) override;
    bool relativePaths() override {
        return false; // the agent runs in ~/.dearsql/agent, not where the user works
    }
    bool canSaveConnections() override {
        return true;
    }
    std::string updateConnection(const std::string& name, const std::string& newName, const std::string& tag,
                                 const std::string& color) override;
    std::string removeConnection(const std::string& name) override;
    std::string saveConnection(const std::string& spec, const std::string& name, const std::string& tag,
                               const std::string& color,
                               std::string& error) override;
    std::pair<bool, std::string> askUi(UiRequest::Kind kind, const std::string& connection, const std::string& text,
                                       const std::string& tag = "", const std::string& color = "");

    mcp::Server tools_{*this, true}; // writes go through approveWrite
    std::unique_ptr<httplib::Server> server_;
    std::string token_;
    AsyncOperation<bool> listenOp_;
    int port_ = 0;
    std::atomic<bool> stopping_ = false; // connect fails fast during stop()

    mutable std::mutex stateMutex_;
    std::vector<McpConnectionInfo> connections_;
    std::pair<std::string, std::string> focus_;

    std::mutex connectMutex_;
    std::condition_variable connectCv_;
    std::string connectRequest_; // set by the tool, consumed by the UI thread
    bool connectTaken_ = false;
    bool connectDone_ = false;
    bool connectOk_ = false;
    bool connectBusy_ = false;
    std::string connectMessage_;

    std::mutex uiMutex_;
    std::deque<std::shared_ptr<UiRequest>> uiRequests_;
};
