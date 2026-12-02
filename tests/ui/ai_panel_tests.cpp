#include "ai/acp_agents.hpp"
#include "application.hpp"
#include "database/s3.hpp"
#include "imgui.h"
#include "imgui_internal.h"
#include "imgui_te_context.h"
#include "imgui_te_engine.h"
#include "ui/markdown_text.hpp"
#include "ui/tab/ai_chat_tab.hpp"
#include "ui/tab_manager.hpp"
#include "utils/db_mcp_server.hpp"
#include <httplib.h>
#include <nlohmann/json.hpp>

// Tests for the assistant chat tab. These drive the real widgets by
// id, so they cover the things a build cannot: that the tab renders, that the
// input exists, and that typing '@' opens the context picker.
namespace {
    // api backend spawns no agent, mcp server or registry fetch under test
    void openAssistantTab(ImGuiTestContext* ctx) {
        auto& app = Application::getInstance();
        app.getAppState()->setSetting("ai_sidebar_backend", "api");
        // a chat tab normally opens from a connection's context menu; unbound works too
        const auto tab = app.getTabManager()->createAIChatTab(nullptr);
        ctx->Yield(2);
        ctx->SetRef(tab->getWindowName().c_str());
        ctx->Yield(2);
    }
} // namespace

void RegisterAiPanelTests(ImGuiTestEngine* engine) {
    ImGuiTest* t = nullptr;

    // the chat's MCP server hands S3 connections to the agent: real http, real bucket
    t = IM_REGISTER_TEST(engine, "Assistant", "Agent tools reach S3");
    t->TestFunc = [](ImGuiTestContext* ctx) {
        const char* endpoint = std::getenv("DEARSQL_TEST_S3_ENDPOINT");
        if (!endpoint) {
            ctx->LogWarning("set DEARSQL_TEST_S3_ENDPOINT / _ACCESS_KEY / _SECRET_KEY");
            return;
        }
        DatabaseConnectionInfo info;
        info.type = DatabaseType::S3;
        info.name = "Bucket Store";
        const std::string ep = endpoint;
        info.host = ep.substr(0, ep.rfind(':'));
        info.port = std::stoi(ep.substr(ep.rfind(':') + 1));
        info.sslmode = SslMode::Disable;
        info.username = std::getenv("DEARSQL_TEST_S3_ACCESS_KEY");
        info.password = std::getenv("DEARSQL_TEST_S3_SECRET_KEY");
        auto db = std::make_shared<S3Database>(info);
        IM_CHECK_NO_RET(db->connect().first);
        const std::string bucket = "dearsql-mcp-ui-test";
        try {
            db->client()->createBucket(bucket);
        } catch (const std::exception&) {
        }

        DbMcpServer server;
        IM_CHECK_NO_RET(server.start());
        server.setConnections({{info.name, "s3", true, nullptr, db->client()}});
        httplib::Client http(server.url().substr(0, server.url().rfind('/')));
        auto call = [&](const nlohmann::json& body) {
            auto r = http.Post("/mcp",
                               {{"Authorization", "Bearer " + server.token()},
                                {"Accept", "application/json, text/event-stream"}},
                               body.dump(), "application/json");
            return r ? r->body : std::string();
        };
        const std::string list = call({{"jsonrpc", "2.0"}, {"id", 1}, {"method", "tools/list"}});
        IM_CHECK(list.find("list_objects") != std::string::npos);
        const std::string buckets =
            call({{"jsonrpc", "2.0"},
                  {"id", 2},
                  {"method", "tools/call"},
                  {"params", {{"name", "list_objects"}, {"arguments", nlohmann::json::object()}}}});
        IM_CHECK(buckets.find(bucket) != std::string::npos);
        server.stop();
        db->client()->deleteBucket(bucket);
    };

    // the agent's connection tools in the app: a local add saves at once under its label, and
    // changing or removing one waits for the chat's buttons and only ever touches its own
    t = IM_REGISTER_TEST(engine, "Assistant", "Agent manages its own connections");
    t->TestFunc = [](ImGuiTestContext* ctx) {
        auto& app = Application::getInstance();
        app.getAppState()->setSetting("ai_sidebar_backend", "api");
        const auto tab = std::dynamic_pointer_cast<AIChatTab>(app.getTabManager()->createAIChatTab(nullptr));
        IM_CHECK_NO_RET(tab != nullptr);
        ctx->Yield(2);
        ctx->SetRef(tab->getWindowName().c_str());
        DbMcpServer& server = tab->panel().toolServer();
        IM_CHECK_NO_RET(server.start());
        // a tool call blocks until the ui thread answers, so it runs on its own thread while
        // the test keeps drawing frames (and clicks the answer)
        struct Call {
            std::thread worker;
            std::shared_ptr<std::atomic<bool>> done = std::make_shared<std::atomic<bool>>(false);
            std::shared_ptr<std::string> out = std::make_shared<std::string>();
        };
        const auto call = [&](const std::string& tool, const nlohmann::json& args) {
            Call c;
            c.worker = std::thread([url = server.url(), token = server.token(), tool, args, done = c.done,
                                    out = c.out] {
                httplib::Client http(url.substr(0, url.rfind('/')));
                http.set_read_timeout(30);
                auto r = http.Post("/mcp",
                                   {{"Authorization", "Bearer " + token},
                                    {"Accept", "application/json, text/event-stream"}},
                                   nlohmann::json{{"jsonrpc", "2.0"},
                                                  {"id", 1},
                                                  {"method", "tools/call"},
                                                  {"params", {{"name", tool}, {"arguments", args}}}}
                                       .dump(),
                                   "application/json");
                *out = r ? r->body : "";
                *done = true;
            });
            return c;
        };
        const auto finish = [&](Call& c, const char* click = nullptr) {
            for (int i = 0; i < 400 && click && !*c.done && !ctx->ItemExists(click); ++i)
                ctx->Yield();
            if (click && !*c.done)
                ctx->ItemClick(click);
            for (int i = 0; i < 400 && !*c.done; ++i) {
                ctx->Yield();
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
            }
            c.worker.join(); // done, or the http timeout ends it
            return *c.out;
        };
        const auto named = [&](const std::string& name) -> std::shared_ptr<DatabaseInterface> {
            for (const auto& db : app.getDatabases())
                if (db && db->getConnectionInfo().name == name)
                    return db;
            return nullptr;
        };

        // localhost: no question, saved with the agent's label (it does not open: nothing listens)
        auto add = call("add_connection",
                        {{"url", "postgres://me@localhost:1/scratch"}, {"name", "agent scratch"}, {"tag", "docker"}});
        std::string out = finish(add);
        auto db = named("agent scratch");
        IM_CHECK_NO_RET(db != nullptr);
        IM_CHECK_STR_EQ(db->getConnectionInfo().envTag.c_str(), "agent-docker");
        IM_CHECK_STR_EQ(db->getConnectionInfo().color.c_str(), "purple");

        // its own: changed once the chat says so
        auto update = call("update_connection", {{"connection", "agent scratch"}, {"name", "agent db"}, {"color", "green"}});
        out = finish(update, "**/Change##approve");
        IM_CHECK(out.find("is now agent db") != std::string::npos);
        IM_CHECK(named("agent db") && named("agent db")->getConnectionInfo().color == "green");

        // removed once the chat says so, after the frame
        auto remove = call("remove_connection", {{"connection", "agent db"}});
        out = finish(remove, "**/Remove##approve");
        ctx->Yield(3);
        IM_CHECK(out.find("Removed the saved connection agent db") != std::string::npos);
        IM_CHECK(named("agent db") == nullptr);
        server.stop();
        app.getTabManager()->closeAllTabs();
    };

    t = IM_REGISTER_TEST(engine, "Assistant", "Open tab");
    t->TestFunc = [](ImGuiTestContext* ctx) {
        openAssistantTab(ctx);
        // the input only exists once the panel is up
        IM_CHECK(ctx->ItemExists("**/##ai_side_text"));
    };

    t = IM_REGISTER_TEST(engine, "Assistant", "At sign opens context picker");
    t->TestFunc = [](ImGuiTestContext* ctx) {
        openAssistantTab(ctx);
        ctx->ItemClick("**/##ai_side_text");
        ctx->KeyChars("@");
        ctx->Yield(3);

        // the picker is a window of its own, opened only while '@' is pending
        IM_CHECK(ImGui::FindWindowByName("##ai_mention_popup") != nullptr);
    };

    t = IM_REGISTER_TEST(engine, "Assistant", "Slash opens command picker");
    t->TestFunc = [](ImGuiTestContext* ctx) {
        openAssistantTab(ctx);
        ctx->ItemClick("**/##ai_side_text");
        ctx->KeyChars("/");
        ctx->Yield(3);

        IM_CHECK(ImGui::FindWindowByName("##ai_mention_popup") != nullptr);
    };

    // a gui app opened from the dock has a minimal PATH, so a bare name would not
    // spawn: every resolved agent command must start with a full path
    t = IM_REGISTER_TEST(engine, "Assistant", "Agent commands resolve to full paths");
    t->TestFunc = [](ImGuiTestContext*) {
        IM_CHECK_STR_EQ(AcpAgents::locateExecutable("sh").value_or("").c_str(), "/bin/sh");
        for (const auto& def : AcpAgents::catalog()) {
            if (const auto argv = AcpAgents::resolveInvocation(def)) {
                IM_CHECK(!argv->empty() && argv->front().starts_with("/"));
            }
        }
    };
}

void RegisterCodeBlockTests(ImGuiTestEngine* engine) {
    ImGuiTest* t = IM_REGISTER_TEST(engine, "Assistant", "Code block copy icon copies the code");
    t->GuiFunc = [](ImGuiTestContext*) {
        ImGui::SetNextWindowSize(ImVec2(520, 260), ImGuiCond_Always);
        ImGui::Begin("md_code_test", nullptr, ImGuiWindowFlags_NoSavedSettings);
        MarkdownText::render(
            "Here:\n\n```sql\nSELECT id, name\nFROM users -- all\nWHERE id = 42;\n```", "c");
        ImGui::End();
    };
    t->TestFunc = [](ImGuiTestContext* ctx) {
        ctx->Yield(2);
        ImGui::SetClipboardText("");
        ctx->ItemClick("**/###copy"); // the first code block's copy button
        IM_CHECK_STR_EQ(ImGui::GetClipboardText(),
                        "SELECT id, name\nFROM users -- all\nWHERE id = 42;");
    };
}
