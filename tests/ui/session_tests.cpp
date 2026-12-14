// open tabs and unsaved sql come back after a restart (TabManager::restoreSession)

#include "app_state.hpp"
#include "application.hpp"
#include "database/file_database.hpp"
#include "imgui_internal.h"
#include "imgui_te_context.h"
#include "imgui_te_engine.h"
#include "ui/tab/mongo_editor_tab.hpp"
#include "ui/tab/redis_editor_tab.hpp"
#include "ui/tab/sql_editor_tab.hpp"
#include "ui/tab/table_viewer_tab.hpp"
#include "ui/tab/workbook_tab.hpp"
#include "ui/tab_manager.hpp"
#include "utils/app_paths.hpp"
#include "utils/session_store.hpp"
#include "utils/xlsx.hpp"
#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <format>
#include <fstream>
#include <iterator>
#include <memory>
#include <vector>

namespace {
    std::shared_ptr<SQLEditorTab> findEditor(TabManager& tabs, const std::string& name) {
        for (const auto& tab : tabs.getTabs())
            if (tab->getName() == name)
                if (auto e = std::dynamic_pointer_cast<SQLEditorTab>(tab))
                    return e;
        return nullptr;
    }
    // restored tabs are placeholders until they show: wait for the real editor
    std::shared_ptr<SQLEditorTab> waitEditor(ImGuiTestContext* ctx, TabManager& tabs,
                                             const std::string name) {
        for (int i = 0; i < 200; ++i) {
            if (auto e = findEditor(tabs, name))
                return e;
            ctx->Yield();
        }
        return nullptr;
    }
} // namespace

void RegisterSessionTests(ImGuiTestEngine* engine) {
    ImGuiTest* t = nullptr;

    // a workspace switch and a quit take the same path: save, close, open again
    t = IM_REGISTER_TEST(engine, "Session", "Unsaved SQL comes back and rebinds");
    t->TestFunc = [](ImGuiTestContext* ctx) {
        auto& app = Application::getInstance();
        IM_CHECK_SILENT(app.sessionStore() != nullptr);
        auto* tabs = app.getTabManager();

        DatabaseConnectionInfo info;
        info.type = DatabaseType::SQLITE;
        info.name = "SessionTestDB";
        info.path = ":memory:";
        auto db = std::make_shared<FileDatabase>(info);
        IM_CHECK_SILENT(db->connect().first);
        db->setConnectionId(4242); // a restored tab finds its connection by id
        app.addDatabase(db);

        auto tab = std::dynamic_pointer_cast<SQLEditorTab>(
            tabs->createSQLEditorTab("", db.get()));
        IM_CHECK_SILENT(tab != nullptr);
        tab->setQuery("SELECT 42 AS answer");
        const std::string name = tab->getName();
        ctx->Yield(2);

        tabs->suspendSession();
        tabs->closeAllTabs();
        tab.reset();
        tabs->restoreSession(app.getCurrentWorkspaceId());

        auto restored = waitEditor(ctx, *tabs, name);
        IM_CHECK_SILENT(restored != nullptr);
        IM_CHECK_STR_EQ(restored->getQuery().c_str(), "SELECT 42 AS answer");
        IM_CHECK(restored->hasUnsavedChanges());
        // no connection is touched until the tab shows; then it binds by id
        for (int i = 0; i < 100 && restored->getDatabaseNode() == nullptr; ++i)
            ctx->Yield();
        IM_CHECK(restored->getDatabaseNode() == db.get());

        // closing the tab is the user's call: it does not come back
        tabs->closeTab(restored->getId());
        ctx->Yield(2);
        tabs->suspendSession();
        tabs->restoreSession(app.getCurrentWorkspaceId());
        IM_CHECK(findEditor(*tabs, name) == nullptr);

        tabs->closeTabsForDatabase(db.get());
        app.removeDatabase(db);
        ctx->Yield();
    };

    // a table viewer comes back as a placeholder that opens on show, filter and all
    t = IM_REGISTER_TEST(engine, "Session", "Table viewer reopens with its filter");
    t->TestFunc = [](ImGuiTestContext* ctx) {
        auto& app = Application::getInstance();
        auto* tabs = app.getTabManager();

        DatabaseConnectionInfo info;
        info.type = DatabaseType::SQLITE;
        info.name = "SessionViewerDB";
        info.path = ":memory:";
        auto db = std::make_shared<FileDatabase>(info);
        IM_CHECK_SILENT(db->connect().first);
        db->executeQuery("CREATE TABLE items (id INTEGER PRIMARY KEY)");
        db->executeQuery("INSERT INTO items (id) VALUES (1), (2), (3)");
        db->setConnectionId(4343);
        app.addDatabase(db);
        db->startTablesLoadAsync(true);
        for (int i = 0; i < 200 && !db->isTablesLoaded(); ++i) {
            db->checkLoadingStatus();
            ctx->Yield();
        }
        IM_CHECK_SILENT(!db->getTables().empty());

        auto viewer = std::dynamic_pointer_cast<TableViewerTab>(
            tabs->createTableViewerTab(db.get(), db->getTables().front()));
        IM_CHECK_SILENT(viewer != nullptr);
        viewer->setFilter("id > 1");
        const std::string name = viewer->getName();
        ctx->Yield(3);

        tabs->suspendSession();
        tabs->closeAllTabs();
        viewer.reset();
        tabs->restoreSession(app.getCurrentWorkspaceId());

        std::shared_ptr<TableViewerTab> restored;
        for (int i = 0; i < 200 && !restored; ++i) {
            ctx->Yield();
            for (const auto& tab : tabs->getTabs())
                if (tab->getName() == name)
                    restored = std::dynamic_pointer_cast<TableViewerTab>(tab);
        }
        IM_CHECK_SILENT(restored != nullptr);
        IM_CHECK_STR_EQ(restored->getCurrentFilter().c_str(), "id > 1");
        for (int i = 0; i < 200 && restored->isLoading(); ++i)
            ctx->Yield();
        IM_CHECK(restored->getTotalRows() == 2);

        tabs->closeTabsForDatabase(db.get());
        app.removeDatabase(db);
        ctx->Yield();
    };

    // a workbook tab comes back on the sheet it showed, with that sheet's filter
    t = IM_REGISTER_TEST(engine, "Session", "Workbook reopens on its sheet");
    t->TestFunc = [](ImGuiTestContext* ctx) {
        auto& app = Application::getInstance();
        auto* tabs = app.getTabManager();
        const auto path = (std::filesystem::temp_directory_path() /
                           std::format("dearsql_session_{}.xlsx",
                                       std::chrono::steady_clock::now().time_since_epoch().count()))
                              .string();
        {
            xlsx::Writer w(path);
            w.beginSheet("cities", {"id"}, {"integer"});
            w.addRow({"1"});
            w.beginSheet("rivers", {"id"}, {"integer"});
            w.addRow({"1"});
            w.addRow({"2"});
            w.addRow({"3"});
            std::string error;
            IM_CHECK_SILENT(w.save(error));
        }
        app.openFile(path);
        std::shared_ptr<WorkbookTab> book;
        for (const auto& tab : tabs->getTabs())
            if (auto b = std::dynamic_pointer_cast<WorkbookTab>(tab))
                book = b;
        IM_CHECK_SILENT(book != nullptr);
        auto* file = book->file();
        book->showSheet("rivers");
        for (int i = 0; i < 300 && !(book->viewer() && !book->viewer()->isLoading()); ++i)
            ctx->Yield();
        IM_CHECK_SILENT(book->viewer() != nullptr);
        book->viewer()->setFilter("id > 1");
        const std::string name = book->getName();
        ctx->Yield(3);

        tabs->suspendSession();
        tabs->closeAllTabs();
        book.reset();
        tabs->restoreSession(app.getCurrentWorkspaceId());

        std::shared_ptr<WorkbookTab> restored;
        for (int i = 0; i < 300 && !(restored && restored->viewer()); ++i) {
            ctx->Yield();
            for (const auto& tab : tabs->getTabs())
                if (tab->getName() == name)
                    restored = std::dynamic_pointer_cast<WorkbookTab>(tab);
        }
        IM_CHECK_SILENT(restored != nullptr && restored->viewer() != nullptr);
        IM_CHECK_STR_EQ(restored->sheet().c_str(), "rivers");
        IM_CHECK_STR_EQ(restored->viewer()->getCurrentFilter().c_str(), "id > 1");
        for (int i = 0; i < 200 && restored->viewer()->isLoading(); ++i)
            ctx->Yield();
        IM_CHECK(restored->viewer()->getTotalRows() == 2);

        std::shared_ptr<DatabaseInterface> db;
        for (const auto& d : app.getDatabases())
            if (d.get() == static_cast<DatabaseInterface*>(file))
                db = d;
        tabs->closeTabsForDatabase(file);
        if (db) {
            app.getAppState()->deleteConnection(db->getConnectionId());
            app.removeDatabase(db);
        }
        ctx->Yield();
        std::filesystem::remove(path);
    };

    // the setting off and on again: a new store, so tabs still open take new keys
    t = IM_REGISTER_TEST(engine, "Session", "Turning restore off and on keeps tabs apart");
    t->TestFunc = [](ImGuiTestContext* ctx) {
        auto& app = Application::getInstance();
        auto* tabs = app.getTabManager();
        const int workspace = app.getCurrentWorkspaceId();
        DatabaseConnectionInfo info;
        info.type = DatabaseType::SQLITE;
        info.name = "SessionToggleDB";
        info.path = ":memory:";
        auto db = std::make_shared<FileDatabase>(info);
        IM_CHECK_SILENT(db->connect().first);
        db->setConnectionId(4646);
        app.addDatabase(db);

        tabs->suspendSession();
        tabs->closeAllTabs();
        tabs->restoreSession(workspace, false);
        const auto editor = [&](const char* sql) {
            auto e = std::dynamic_pointer_cast<SQLEditorTab>(tabs->createSQLEditorTab("", db.get()));
            e->setQuery(sql);
        };
        editor("SELECT 1");
        editor("SELECT 2");
        ctx->Yield(2);
        app.setRestoreTabs(false);
        app.setRestoreTabs(true);
        editor("SELECT 3");
        ctx->Yield(2);
        tabs->suspendSession();

        std::int64_t active = 0;
        const auto saved = app.sessionStore()->load(workspace, &active);
        IM_CHECK_EQ(saved.size(), (size_t)3);
        std::vector<std::string> drafts;
        for (const auto& s : saved)
            drafts.push_back(s.draft.value_or(""));
        std::ranges::sort(drafts);
        IM_CHECK(drafts == std::vector<std::string>({"SELECT 1", "SELECT 2", "SELECT 3"}));

        tabs->restoreSession(workspace, false);
        tabs->closeTabsForDatabase(db.get());
        app.removeDatabase(db);
        ctx->Yield();
    };

    // mongo and redis editors keep their text; with no connection left they open unbound
    t = IM_REGISTER_TEST(engine, "Session", "Mongo and Redis editors keep their text");
    t->TestFunc = [](ImGuiTestContext* ctx) {
        auto& app = Application::getInstance();
        auto* tabs = app.getTabManager();
        const int workspace = app.getCurrentWorkspaceId();
        constexpr const char* kMongo = R"({ "collection": "users", "command": "find" })";
        constexpr const char* kRedis = "AUTH hunter2-session-secret"; // must not hit disk plain

        tabs->suspendSession();
        tabs->closeAllTabs();
        tabs->restoreSession(workspace, false);
        auto mongo = std::make_shared<MongoEditorTab>("Mongo draft", nullptr);
        auto redis = std::make_shared<RedisEditorTab>("Redis draft", nullptr);
        tabs->addTab(mongo);
        tabs->addTab(redis);
        mongo->setText(kMongo);
        redis->setText(kRedis);
        ctx->Yield(2);
        tabs->suspendSession();

        std::int64_t active = 0;
        int found = 0;
        for (const auto& s : app.sessionStore()->load(workspace, &active)) {
            if (s.name == "Mongo draft") {
                IM_CHECK_EQ(s.kind, static_cast<int>(TabType::MONGO_EDITOR));
                IM_CHECK_STR_EQ(s.draft.value_or("").c_str(), kMongo);
                ++found;
            } else if (s.name == "Redis draft") {
                IM_CHECK_EQ(s.kind, static_cast<int>(TabType::REDIS_EDITOR));
                IM_CHECK_STR_EQ(s.draft.value_or("").c_str(), kRedis);
                ++found;
            }
        }
        IM_CHECK_EQ(found, 2);
        // sealed: neither the database nor its wal holds the text
        for (const char* f : {"session.db", "session.db-wal"}) {
            std::ifstream in(AppPaths::dataDir() / f, std::ios::binary);
            const std::string bytes((std::istreambuf_iterator<char>(in)), {});
            IM_CHECK(bytes.find("hunter2-session-secret") == std::string::npos);
        }

        tabs->closeAllTabs();
        mongo.reset();
        redis.reset();
        tabs->restoreSession(workspace);
        std::shared_ptr<MongoEditorTab> m;
        std::shared_ptr<RedisEditorTab> r;
        for (int i = 0; i < 200 && !(m && r); ++i) {
            for (const auto& tab : tabs->getTabs()) {
                if (!m)
                    m = std::dynamic_pointer_cast<MongoEditorTab>(tab);
                if (!r)
                    r = std::dynamic_pointer_cast<RedisEditorTab>(tab);
                // a placeholder opens when it shows: show each in turn
                if (!std::dynamic_pointer_cast<MongoEditorTab>(tab) &&
                    !std::dynamic_pointer_cast<RedisEditorTab>(tab))
                    if (auto* w = ImGui::FindWindowByName(tab->getWindowName().c_str()))
                        ctx->WindowFocus(w->ID);
            }
            ctx->Yield();
        }
        IM_CHECK_SILENT(m != nullptr && r != nullptr);
        IM_CHECK_STR_EQ(m->draft().value_or("").c_str(), kMongo);
        IM_CHECK_STR_EQ(r->draft().value_or("").c_str(), kRedis);
        tabs->closeAllTabs();
        ctx->Yield();
    };

    // the numbers behind "fast": 20 editors, one with a 1 MB draft
    t = IM_REGISTER_TEST(engine, "Session", "Twenty tabs save and restore quickly");
    t->TestFunc = [](ImGuiTestContext* ctx) {
        auto& app = Application::getInstance();
        auto* tabs = app.getTabManager();
        DatabaseConnectionInfo info;
        info.type = DatabaseType::SQLITE;
        info.name = "SessionPerfDB";
        info.path = ":memory:";
        auto db = std::make_shared<FileDatabase>(info);
        IM_CHECK_SILENT(db->connect().first);
        db->setConnectionId(4444);
        app.addDatabase(db);

        std::string big;
        while (big.size() < 1'000'000)
            big += "SELECT id, name, created_at FROM customers WHERE id = 42;\n";
        for (int i = 0; i < 20; ++i) {
            auto e = std::dynamic_pointer_cast<SQLEditorTab>(tabs->createSQLEditorTab("", db.get()));
            e->setQuery(i == 0 ? big : "SELECT " + std::to_string(i));
        }
        using clock = std::chrono::steady_clock;
        const auto us = [](clock::time_point a) {
            return std::chrono::duration_cast<std::chrono::microseconds>(clock::now() - a).count();
        };
        auto t0 = clock::now();
        tabs->syncSession(); // the ui thread's part of a save
        const auto syncUs = us(t0);
        t0 = clock::now();
        tabs->suspendSession(); // + waiting for the disk
        const auto flushUs = us(t0);
        tabs->closeAllTabs();
        t0 = clock::now();
        tabs->restoreSession(app.getCurrentWorkspaceId());
        const auto restoreUs = us(t0);
        ctx->LogInfo("session perf: sync %lld us, flush %lld us, restore %lld us", (long long)syncUs,
                     (long long)flushUs, (long long)restoreUs);
        IM_CHECK(tabs->getTabCount() == 20);
        tabs->syncSession(); // the restore's new tab list
        // no new work per frame once saved: the next sync finds nothing changed
        t0 = clock::now();
        tabs->syncSession();
        ctx->LogInfo("session perf: idle sync %lld us", (long long)us(t0));

        tabs->closeTabsForDatabase(db.get());
        tabs->closeAllTabs();
        app.removeDatabase(db);
        ctx->Yield();
    };

    // tabs never connect at launch: only the one that shows, and only once it shows
    t = IM_REGISTER_TEST(engine, "Session", "Only the shown tab connects");
    t->TestFunc = [](ImGuiTestContext* ctx) {
        auto& app = Application::getInstance();
        auto* tabs = app.getTabManager();
        auto* store = app.sessionStore();
        IM_CHECK_SILENT(store != nullptr);
        const int workspace = app.getCurrentWorkspaceId();

        std::vector<std::shared_ptr<FileDatabase>> dbs;
        std::vector<SavedTab> saved;
        for (int i = 0; i < 3; ++i) {
            DatabaseConnectionInfo info;
            info.type = DatabaseType::SQLITE;
            info.name = "Lazy" + std::to_string(i);
            info.path = (AppPaths::dataDir() / ("lazy" + std::to_string(i) + ".sqlite")).string();
            auto db = std::make_shared<FileDatabase>(info);
            db->setConnectionId(4500 + i);
            app.addDatabase(db);
            dbs.push_back(db);
            saved.push_back({.key = store->newKey(),
                             .kind = static_cast<int>(TabType::SQL_EDITOR),
                             .name = "Lazy editor " + std::to_string(i),
                             .connectionId = 4500 + i,
                             .database = "main",
                             .state = "{}"});
        }
        const std::int64_t activeKey = saved[1].key;

        tabs->suspendSession();
        tabs->closeAllTabs();
        store->saveTabs(workspace, saved, activeKey);
        store->flush();
        tabs->restoreSession(workspace);
        IM_CHECK_EQ(tabs->getTabCount(), (size_t)3);

        auto lazy1 = waitEditor(ctx, *tabs, "Lazy editor 1");
        IM_CHECK_SILENT(lazy1 != nullptr);
        for (int i = 0; i < 200 && lazy1->getDatabaseNode() == nullptr; ++i)
            ctx->Yield();
        IM_CHECK(lazy1->getDatabaseNode() == dbs[1].get());
        ctx->Yield(20);
        // hidden tabs are still placeholders: no editor built, nothing connected for them
        IM_CHECK(findEditor(*tabs, "Lazy editor 0") == nullptr);
        IM_CHECK(findEditor(*tabs, "Lazy editor 2") == nullptr);

        tabs->closeAllTabs();
        for (auto& db : dbs) {
            tabs->closeTabsForDatabase(db.get());
            app.removeDatabase(db);
        }
        ctx->Yield();
    };

    // the real launch path, across processes: run ui_tests with DEARSQL_UI_TESTS_REAL_HOME=1,
    // HOME=<scratch dir> and DEARSQL_SESSION_RELAUNCH=seed once, then =check (twice, which
    // also proves a quick quit keeps the tabs). does nothing without the variable
    t = IM_REGISTER_TEST(engine, "Session", "Relaunch");
    t->TestFunc = [](ImGuiTestContext* ctx) {
        const char* mode = std::getenv("DEARSQL_SESSION_RELAUNCH");
        if (!mode)
            return;
        constexpr const char* kText = "SELECT 'it came back' AS relaunch";
        auto& app = Application::getInstance();
        auto* tabs = app.getTabManager();
        if (std::string(mode) == "seed") {
            DatabaseConnectionInfo info;
            info.type = DatabaseType::SQLITE;
            info.name = "RelaunchDB";
            info.path = ":memory:";
            static auto db = std::make_shared<FileDatabase>(info); // lives until exit
            IM_CHECK_SILENT(db->connect().first);
            auto tab = std::dynamic_pointer_cast<SQLEditorTab>(tabs->createSQLEditorTab("", db.get()));
            IM_CHECK_SILENT(tab != nullptr);
            tab->setQuery(kText);
            ctx->Yield(3); // the quit saves the rest
            return;
        }
        IM_CHECK_EQ(tabs->getTabCount(), (size_t)1);
        const std::string name = tabs->getTabs().front()->getName(); // a copy: the swap frees it
        const auto restored = waitEditor(ctx, *tabs, name);
        IM_CHECK_SILENT(restored != nullptr);
        IM_CHECK_STR_EQ(restored->getQuery().c_str(), kText);
        IM_CHECK(restored->hasUnsavedChanges());
    };
}
