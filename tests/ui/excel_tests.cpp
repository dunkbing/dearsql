#include "app_state.hpp"
#include "application.hpp"
#include "database/file_database.hpp"
#include "imgui_te_context.h"
#include "imgui_te_engine.h"
#include "license/license_manager.hpp"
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

    // opening a file (drop, menu, finder) shows it: the row and its tables open by themselves
    t = IM_REGISTER_TEST(engine, "Excel", "Opening a file shows its tables");
    t->TestFunc = [](ImGuiTestContext* ctx) {
        const auto path = (std::filesystem::temp_directory_path() /
                           std::format("dearsql_ui_{}.xlsx",
                                       std::chrono::steady_clock::now().time_since_epoch().count()))
                              .string();
        {
            xlsx::Writer w(path);
            w.beginSheet("cities", {"id", "name"}, {"integer", "text"});
            w.addRow({"1", "hanoi"});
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
        // nothing but frames: the sidebar connects, opens and loads on its own
        for (int i = 0; i < 300 && !(file->isTablesLoaded() && !file->getTables().empty()); ++i)
            ctx->Yield();
        IM_CHECK(file->isTablesLoaded());
        IM_CHECK_EQ(file->getTables().size(), 1u);
        ctx->SetRef("Databases");
        const auto tables = ctx->ItemInfo(
            std::format("**/###sqlite_tables_{:p}", static_cast<void*>(file)).c_str());
        IM_CHECK((tables.StatusFlags & ImGuiItemStatusFlags_Opened) != 0);
        IM_CHECK(!app.isRevealing(db.get()));
        // a workbook has only sheets
        IM_CHECK(!ctx->ItemExists(
            std::format("**/###sqlite_views_{:p}", static_cast<void*>(file)).c_str()));
        IM_CHECK(!ctx->ItemExists(
            std::format("**/###sqlite_sequences_{:p}", static_cast<void*>(file)).c_str()));

        // its menu can show the file (not clicked: that would open finder)
        ctx->ItemClick(std::format("**/###db_{:p}", static_cast<void*>(db.get())).c_str(),
                       ImGuiMouseButton_Right);
        ctx->Yield(2);
        IM_CHECK(ctx->ItemExists("//$FOCUSED/Show in Finder"));
        ctx->KeyPress(ImGuiKey_Escape);
        ctx->Yield(2);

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
