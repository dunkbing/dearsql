// open tabs and unsaved sql come back after a restart (TabManager::restoreSession)

#include "application.hpp"
#include "database/file_database.hpp"
#include "imgui_te_context.h"
#include "imgui_te_engine.h"
#include "ui/tab/sql_editor_tab.hpp"
#include "ui/tab/table_viewer_tab.hpp"
#include "ui/tab_manager.hpp"
#include <chrono>
#include <memory>

namespace {
    std::shared_ptr<SQLEditorTab> findEditor(TabManager& tabs, const std::string& name) {
        for (const auto& tab : tabs.getTabs())
            if (tab->getName() == name)
                if (auto e = std::dynamic_pointer_cast<SQLEditorTab>(tab))
                    return e;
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

        auto restored = findEditor(*tabs, name);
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
}
