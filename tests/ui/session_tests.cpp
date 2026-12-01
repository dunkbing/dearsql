// open tabs and unsaved sql come back after a restart (TabManager::restoreSession)

#include "application.hpp"
#include "database/file_database.hpp"
#include "imgui_te_context.h"
#include "imgui_te_engine.h"
#include "ui/tab/sql_editor_tab.hpp"
#include "ui/tab_manager.hpp"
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
}
