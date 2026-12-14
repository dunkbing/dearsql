#include "app_state.hpp"
#include "application.hpp"
#include "database/file_database.hpp"
#include "imgui_internal.h"
#include "imgui_te_context.h"
#include "imgui_te_engine.h"
#include "license/license_manager.hpp"
#include "ui/tab/table_viewer_tab.hpp"
#include "ui/tab/workbook_tab.hpp"
#include "ui/tab_manager.hpp"
#include "utils/xlsx.hpp"
#include <algorithm>
#include <chrono>
#include <filesystem>
#include <format>
#include <fstream>

void RegisterExcelTests(ImGuiTestEngine* engine) {
    // a workbook opens like a database file: a connection, its sheets as tables, rows in
    // the viewer, and edits refused
    ImGuiTest* t = IM_REGISTER_TEST(engine, "Excel", "Workbook opens as tables");
    t->TestFunc = [](ImGuiTestContext* ctx) {
        const auto path = (std::filesystem::temp_directory_path() /
                           std::format("dearsql_ui_{}.xlsx",
                                       std::chrono::steady_clock::now().time_since_epoch().count()))
                              .string();
        {
            xlsx::Writer w(path);
            w.beginSheet("people", {"id", "name"}, {"integer", "text"});
            w.addRow({"1", "ada_lovelace"});
            w.addRow({"2", "grace_hopper"});
            std::string error;
            IM_CHECK_SILENT(w.save(error));
        }
        auto& app = Application::getInstance();
        app.openFile(path);
        std::shared_ptr<DatabaseInterface> db;
        for (const auto& d : app.getDatabases())
            if (auto* f = dynamic_cast<FileDatabase*>(d.get());
                f && std::filesystem::exists(f->getPath()) &&
                std::filesystem::equivalent(f->getPath(), path))
                db = d;
        IM_CHECK_SILENT(db != nullptr);
        IM_CHECK(db->getConnectionInfo().readOnly);
        // connected off the ui thread, like the sidebar does
        for (int i = 0; i < 300 && !db->isConnected(); ++i) {
            db->checkConnectionStatusAsync();
            ctx->Yield();
        }
        IM_CHECK_SILENT(db->isConnected());
        auto* file = dynamic_cast<FileDatabase*>(db.get());
        file->startTablesLoadAsync();
        for (int i = 0; i < 300 && !file->isTablesLoaded(); ++i) {
            file->checkLoadingStatus();
            ctx->Yield();
        }
        const auto& tables = file->getTables();
        const auto people = std::ranges::find(tables, std::string("people"), &Table::name);
        IM_CHECK_SILENT(people != tables.end());

        auto* tabs = app.getTabManager();
        const auto tab = tabs->createTableViewerTab(file, *people);
        ctx->Yield(3);
        ctx->SetRef(tab->getWindowName().c_str());
        for (int i = 0; i < 300 && !ctx->ItemExists("**/grace_hopper"); ++i)
            ctx->Yield();
        IM_CHECK(ctx->ItemExists("**/ada_lovelace"));

        const auto write = file->executeQuery("DELETE FROM people");
        IM_CHECK(!write.success());

        tabs->closeTabsForDatabase(file);
        // opening it again once disconnected reconnects off the ui thread too
        db->disconnect();
        app.openFile(path);
        IM_CHECK(!db->isConnected() && db->isConnecting());
        app.openFile(path); // still loading: no second connect
        for (int i = 0; i < 300 && !db->isConnected(); ++i) {
            db->checkConnectionStatusAsync();
            ctx->Yield();
        }
        IM_CHECK(db->isConnected());
        app.getAppState()->deleteConnection(db->getConnectionId());
        app.removeDatabase(db);
        ctx->Yield();
        std::filesystem::remove(path);
    };

    // opening a workbook (drop, menu, finder) opens its tab on the first sheet, with the
    // sheets in the bar under the grid; the sidebar row has no children, like a csv
    t = IM_REGISTER_TEST(engine, "Excel", "Opening a file opens its workbook tab");
    t->TestFunc = [](ImGuiTestContext* ctx) {
        const auto path = (std::filesystem::temp_directory_path() /
                           std::format("dearsql_ui_{}.xlsx",
                                       std::chrono::steady_clock::now().time_since_epoch().count()))
                              .string();
        {
            xlsx::Writer w(path);
            w.beginSheet("cities", {"id", "name"}, {"integer", "text"});
            w.addRow({"1", "hanoi"});
            w.beginSheet("rivers", {"id", "name"}, {"integer", "text"});
            w.addRow({"1", "mekong"});
            std::string error;
            IM_CHECK_SILENT(w.save(error));
        }
        auto& app = Application::getInstance();
        app.openFile(path);
        std::shared_ptr<DatabaseInterface> db;
        for (const auto& d : app.getDatabases())
            if (auto* f = dynamic_cast<FileDatabase*>(d.get());
                f && std::filesystem::exists(f->getPath()) &&
                std::filesystem::equivalent(f->getPath(), path))
                db = d;
        IM_CHECK_SILENT(db != nullptr);
        auto* file = dynamic_cast<FileDatabase*>(db.get());
        auto* tabs = app.getTabManager();
        WorkbookTab* book = nullptr;
        for (const auto& tab : tabs->getTabs())
            if (auto* b = dynamic_cast<WorkbookTab*>(tab.get()); b && b->file() == file)
                book = b;
        IM_CHECK_SILENT(book != nullptr);

        // nothing but frames: the tab connects and loads on its own
        ctx->SetRef(book->getWindowName().c_str());
        for (int i = 0; i < 300 && !ctx->ItemExists("**/hanoi"); ++i)
            ctx->Yield();
        IM_CHECK(ctx->ItemExists("**/hanoi"));
        IM_CHECK(!ctx->ItemExists("**/JSON"));
        ctx->ItemClick("**/rivers");
        for (int i = 0; i < 300 && !ctx->ItemExists("**/mekong"); ++i)
            ctx->Yield();
        IM_CHECK(ctx->ItemExists("**/mekong"));
        IM_CHECK_EQ(book->sheet(), std::string("rivers"));

        // the sidebar: no tables, views or sequences, and the reveal is over
        ctx->SetRef("Databases");
        for (const char* node : {"sqlite_tables", "sqlite_views", "sqlite_sequences"})
            IM_CHECK(!ctx->ItemExists(
                std::format("**/###{}_{:p}", node, static_cast<void*>(file)).c_str()));
        IM_CHECK(!app.isRevealing(db.get()));

        // a short menu, like a csv (show in finder not clicked: that would open finder)
        ctx->ItemClick(std::format("**/###db_{:p}", static_cast<void*>(db.get())).c_str(),
                       ImGuiMouseButton_Right);
        ctx->Yield(2);
        IM_CHECK(ctx->ItemExists("//$FOCUSED/Open Workbook"));
        IM_CHECK(ctx->ItemExists("//$FOCUSED/Show in Finder"));
        IM_CHECK(!ctx->ItemExists("//$FOCUSED/Show Diagram"));
        ctx->KeyPress(ImGuiKey_Escape);
        ctx->Yield(2);

        tabs->closeTabsForDatabase(file);
        app.getAppState()->deleteConnection(db->getConnectionId());
        app.removeDatabase(db);
        ctx->Yield();
        std::filesystem::remove(path);
    };

    // a workbook that can't be read shows its error and stays put: no new attempt each frame,
    // only when Retry is clicked
    t = IM_REGISTER_TEST(engine, "Excel", "A broken workbook shows its error");
    t->TestFunc = [](ImGuiTestContext* ctx) {
        const auto path = (std::filesystem::temp_directory_path() /
                           std::format("dearsql_ui_{}.xlsx",
                                       std::chrono::steady_clock::now().time_since_epoch().count()))
                              .string();
        { std::ofstream(path) << "not a workbook"; }
        auto& app = Application::getInstance();
        app.openFile(path);
        std::shared_ptr<DatabaseInterface> db;
        for (const auto& d : app.getDatabases())
            if (auto* f = dynamic_cast<FileDatabase*>(d.get());
                f && std::filesystem::exists(f->getPath()) &&
                std::filesystem::equivalent(f->getPath(), path))
                db = d;
        IM_CHECK_SILENT(db != nullptr);
        auto* file = dynamic_cast<FileDatabase*>(db.get());
        auto* tabs = app.getTabManager();
        WorkbookTab* book = nullptr;
        for (const auto& tab : tabs->getTabs())
            if (auto* b = dynamic_cast<WorkbookTab*>(tab.get()); b && b->file() == file)
                book = b;
        IM_CHECK_SILENT(book != nullptr);

        ctx->SetRef(book->getWindowName().c_str());
        for (int i = 0; i < 300 && !ctx->ItemExists("**/Retry"); ++i)
            ctx->Yield();
        IM_CHECK(ctx->ItemExists("**/Retry"));
        for (int i = 0; i < 20; ++i) {
            IM_CHECK(!db->isConnecting());
            ctx->Yield();
        }
        ctx->ItemClick("**/Retry");
        IM_CHECK(db->isConnecting() || ctx->ItemExists("**/Retry"));
        for (int i = 0; i < 300 && !ctx->ItemExists("**/Retry"); ++i)
            ctx->Yield();
        IM_CHECK(ctx->ItemExists("**/Retry"));
        IM_CHECK(!db->isConnected());

        tabs->closeTabsForDatabase(file);
        app.getAppState()->deleteConnection(db->getConnectionId());
        app.removeDatabase(db);
        ctx->Yield();
        std::filesystem::remove(path);
    };

    // many sheets scroll in the bar instead of pushing paging off the tab; showing a sheet
    // brings it into view
    t = IM_REGISTER_TEST(engine, "Excel", "Many sheets scroll in the bar");
    t->TestFunc = [](ImGuiTestContext* ctx) {
        const auto path = (std::filesystem::temp_directory_path() /
                           std::format("dearsql_ui_{}.xlsx",
                                       std::chrono::steady_clock::now().time_since_epoch().count()))
                              .string();
        {
            xlsx::Writer w(path);
            for (int i = 0; i < 40; ++i) {
                w.beginSheet(std::format("sheet_{:02}", i), {"id"}, {"integer"});
                w.addRow({"1"});
            }
            std::string error;
            IM_CHECK_SILENT(w.save(error));
        }
        auto& app = Application::getInstance();
        app.openFile(path);
        std::shared_ptr<DatabaseInterface> db;
        for (const auto& d : app.getDatabases())
            if (auto* f = dynamic_cast<FileDatabase*>(d.get());
                f && std::filesystem::exists(f->getPath()) &&
                std::filesystem::equivalent(f->getPath(), path))
                db = d;
        IM_CHECK_SILENT(db != nullptr);
        auto* file = dynamic_cast<FileDatabase*>(db.get());
        auto* tabs = app.getTabManager();
        WorkbookTab* book = nullptr;
        for (const auto& tab : tabs->getTabs())
            if (auto* b = dynamic_cast<WorkbookTab*>(tab.get()); b && b->file() == file)
                book = b;
        IM_CHECK_SILENT(book != nullptr);

        ctx->SetRef(book->getWindowName().c_str());
        for (int i = 0; i < 300 && !(book->viewer() && !book->viewer()->isLoading()); ++i)
            ctx->Yield();
        ctx->Yield(3); // paging's width settles a frame later
        ImGuiWindow* window = ctx->GetWindowByRef("");
        IM_CHECK_SILENT(window != nullptr);
        const auto next = ctx->ItemInfo("**/>");
        IM_CHECK(next.ID != 0 && next.RectFull.Max.x <= window->InnerRect.Max.x + 1);
        // the bar: the one child that scrolls sideways
        const auto findBar = [&]() -> ImGuiWindow* {
            for (ImGuiWindow* child : window->DC.ChildWindows)
                if (child->ScrollMax.x > 0)
                    return child;
            return nullptr;
        };
        ImGuiWindow* bar = findBar();
        IM_CHECK_SILENT(bar != nullptr);
        IM_CHECK(bar->Scroll.x == 0);

        // the last sheet sits at the end of the bar
        book->showSheet("sheet_39");
        ctx->Yield(3);
        bar = findBar();
        IM_CHECK_SILENT(bar != nullptr);
        IM_CHECK(bar->Scroll.x > 0 && bar->Scroll.x == bar->ScrollMax.x);
        IM_CHECK(ctx->ItemInfo("**/>").RectFull.Max.x <= window->InnerRect.Max.x + 1);

        tabs->closeTabsForDatabase(file);
        app.getAppState()->deleteConnection(db->getConnectionId());
        app.removeDatabase(db);
        ctx->Yield();
        std::filesystem::remove(path);
    };

    // at the free tier's limit a database file can't open: an alert says so, no connection is
    // added. a csv still opens in its editor
    t = IM_REGISTER_TEST(engine, "Excel", "Opening a file at the connection limit");
    t->TestFunc = [](ImGuiTestContext* ctx) {
        auto& app = Application::getInstance();
        if (LicenseManager::instance().hasValidLicense())
            return; // no limit to reach
        const auto dir = std::filesystem::temp_directory_path() /
                         std::format("dearsql_ui_limit_{}",
                                     std::chrono::steady_clock::now().time_since_epoch().count());
        std::filesystem::create_directories(dir);
        std::vector<std::shared_ptr<DatabaseInterface>> padding;
        while (app.getDatabases().size() < kFreeConnectionLimit) {
            DatabaseConnectionInfo info;
            info.type = DatabaseType::SQLITE;
            info.path = (dir / std::format("pad{}.sqlite", padding.size())).string();
            info.name = std::format("pad{}", padding.size());
            padding.push_back(DatabaseFactory::createDatabase(info));
            app.addDatabase(padding.back());
        }
        const auto count = app.getDatabases().size();

        const auto book = (dir / "book.xlsx").string();
        {
            xlsx::Writer w(book);
            w.beginSheet("s", {"id"}, {"integer"});
            w.addRow({"1"});
            std::string error;
            IM_CHECK_SILENT(w.save(error));
        }
        app.openFile(book);
        ctx->Yield(3);
        IM_CHECK_EQ(app.getDatabases().size(), count);
        IM_CHECK(ctx->ItemExists("//Connection Limit Reached###imshell_alert/OK"));
        ctx->ItemClick("//Connection Limit Reached###imshell_alert/OK");
        ctx->Yield(3);

        const auto csv = (dir / "rows.csv").string();
        { std::ofstream(csv) << "a,b\n1,2\n"; }
        auto* tabs = app.getTabManager();
        const auto before = tabs->getTabs().size();
        app.openFile(csv);
        ctx->Yield(3);
        IM_CHECK(!ctx->ItemExists("//Connection Limit Reached###imshell_alert/OK"));
        IM_CHECK_EQ(tabs->getTabs().size(), before + 1);
        tabs->closeTab(tabs->getTabs().back()->getId());

        for (const auto& d : padding)
            app.removeDatabase(d);
        ctx->Yield();
        std::filesystem::remove_all(dir);
    };
}
