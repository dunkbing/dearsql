#include "application.hpp"
#include "database/db_interface.hpp"
#include "database/file_database.hpp"
#include "imgui_te_context.h"
#include "imgui_te_engine.h"
#include "ui/alert.hpp"
#include "ui/connection_dialog.hpp"
#include "ui/input_dialog.hpp"
#include "ui/settings_dialog.hpp"
#include <cstdlib>
#include <format>

// helper function to create a test database
static std::shared_ptr<DatabaseInterface> createTestDatabase(const std::string& name) {
    DatabaseConnectionInfo connInfo;
    connInfo.type = DatabaseType::SQLITE;
    connInfo.name = name;
    connInfo.path = ":memory:";

    auto db = std::make_shared<FileDatabase>(connInfo);
    if (db) {
        auto [success, error] = db->connect();
        if (!success) {
            return nullptr;
        }
    }
    return db;
}

void RegisterSidebarTests(ImGuiTestEngine* engine) {
    ImGuiTest* t = nullptr;

    // test: sidebar visibility toggle
    t = IM_REGISTER_TEST(engine, "Sidebar", "Toggle Visibility");
    t->GuiFunc = nullptr; // main loop handles rendering
    t->TestFunc = [](ImGuiTestContext* ctx) {
        auto& app = Application::getInstance();

        // check sidebar is visible by default
        IM_CHECK(app.isSidebarVisible() == true);

        // toggle sidebar off
        app.setSidebarVisible(false);
        ctx->Yield(); // wait one frame

        IM_CHECK(app.isSidebarVisible() == false);

        // toggle sidebar on
        app.setSidebarVisible(true);
        ctx->Yield(); // wait one frame

        IM_CHECK(app.isSidebarVisible() == true);
    };

    // a pasted url's ssh params fill the tunnel fields; a later url without them keeps them
    t = IM_REGISTER_TEST(engine, "Sidebar", "Pasted URL fills the SSH tunnel");
    t->TestFunc = [](ImGuiTestContext* ctx) {
        ConnectionDialog::instance().show(&Application::getInstance());
        ctx->Yield(5);
        ctx->SetRef("//$FOCUSED"); // the modal's title carries a ### id suffix
        ctx->ComboClick("##conn_type/PostgreSQL");
        ctx->ItemClick("URL##connect_by");
        ctx->ItemInputValue("##conn_url",
                            "postgres://u@db.internal/app?dearsql_ssh=deploy@bastion:2222"
                            "&dearsql_ssh_key=/keys/id_ed25519");
        // the ssh fields show the frame after the url applies
        for (int i = 0; i < 120 && !ctx->ItemExists("##ssh_host"); ++i)
            ctx->Yield();
        ctx->Yield(2);
        IM_CHECK_STR_EQ(ctx->ItemReadAsString("##ssh_host"), "bastion");
        IM_CHECK_STR_EQ(ctx->ItemReadAsString("##ssh_port"), "2222");
        IM_CHECK_STR_EQ(ctx->ItemReadAsString("##ssh_user"), "deploy");
        IM_CHECK_STR_EQ(ctx->ItemReadAsString("##ssh_key"), "/keys/id_ed25519");

        ctx->ItemInputValue("##conn_url", "postgres://u@db2.internal/app");
        ctx->Yield(2);
        IM_CHECK_STR_EQ(ctx->ItemReadAsString("##ssh_host"), "bastion");
        IM_CHECK_STR_EQ(ctx->ItemReadAsString("##ssh_user"), "deploy");
        ctx->ItemClick("**/Cancel##conn");
        ctx->Yield(2);
        IM_CHECK(!ConnectionDialog::instance().isOpen());
    };

    // editing an open ssh connection shows and saves the remote server, not the tunnel's local
    // end (#150). needs the ssh test server from scripts/run-tests
    t = IM_REGISTER_TEST(engine, "Sidebar", "Edit keeps the SSH remote host");
    t->TestFunc = [](ImGuiTestContext* ctx) {
        const char* sshHost = std::getenv("DEARSQL_TEST_SSH_HOST");
        const char* sshPass = std::getenv("DEARSQL_TEST_SSH_PASSWORD");
        const char* pgHost = std::getenv("DEARSQL_TEST_SSH_PG_REMOTE_HOST");
        if (!sshHost || !sshPass || !pgHost) {
            ctx->LogInfo("skipped: DEARSQL_TEST_SSH_* not set");
            return;
        }
        auto& app = Application::getInstance();
        DatabaseConnectionInfo info;
        const auto env = [](const char* name, const char* fallback) {
            const char* v = std::getenv(name);
            return std::string(v ? v : fallback);
        };
        info.name = "ssh_edit_test";
        info.type = DatabaseType::POSTGRESQL;
        info.host = pgHost;
        info.port = 5432;
        info.database = "postgres";
        info.username = "postgres";
        info.password = env("DEARSQL_TEST_PG_PASSWORD", "postgres");
        info.sslmode = SslMode::Disable;
        info.ssh.enabled = true;
        info.ssh.host = sshHost;
        info.ssh.port = std::stoi(env("DEARSQL_TEST_SSH_PORT", "22"));
        info.ssh.username = env("DEARSQL_TEST_SSH_USER", "testuser");
        info.ssh.authMethod = SSHAuthMethod::Password;
        info.ssh.password = sshPass;
        SavedConnection saved;
        saved.connectionInfo = info;
        saved.workspaceId = app.getCurrentWorkspaceId();
        const int id = app.saveConnection(saved);
        IM_CHECK_SILENT(id > 0);
        auto db = DatabaseFactory::createDatabase(info);
        db->setConnectionId(id);
        IM_CHECK_SILENT(db->connect().first);
        app.addDatabase(db);
        IM_CHECK_STR_EQ(db->getConnectionInfo().host.c_str(), "127.0.0.1"); // through the tunnel

        ConnectionDialog::instance().showEdit(&app, db);
        ctx->Yield(5);
        ctx->SetRef("//$FOCUSED");
        ctx->ItemClick("**/Update##conn");
        for (int i = 0; i < 600 && ConnectionDialog::instance().isOpen(); ++i)
            ctx->Yield();
        IM_CHECK(!ConnectionDialog::instance().isOpen());
        for (const auto& c : app.getAppState()->getSavedConnections())
            if (c.id == id) {
                IM_CHECK_STR_EQ(c.connectionInfo.host.c_str(), pgHost);
                IM_CHECK_EQ(c.connectionInfo.port, 5432);
            }

        app.getAppState()->deleteConnection(id);
        for (const auto& d : std::vector(app.getDatabases()))
            if (d->getConnectionId() == id)
                app.removeDatabase(d);
        ctx->Yield(2);
    };

    // test: a connection an agent saves with `dearsql connect` shows without a relaunch
    t = IM_REGISTER_TEST(engine, "Sidebar", "Connection saved by the cli appears");
    t->TestFunc = [](ImGuiTestContext* ctx) {
        const char* cli = std::getenv("DEARSQL_TEST_CLI");
        if (!cli) {
            ctx->LogInfo("skipped: set DEARSQL_TEST_CLI to the dearsql binary");
            return;
        }
        auto& app = Application::getInstance();
        const auto has = [&] {
            for (const auto& d : app.getDatabases())
                if (d->getConnectionInfo().name == "cli_saved.sqlite")
                    return true;
            return false;
        };
        IM_CHECK(!has());
        const std::string dir = std::getenv("HOME");
        const std::string cmd = std::format(
            "sqlite3 '{0}/cli_saved.sqlite' 'CREATE TABLE t (id INTEGER)' && '{1}' connect "
            "'{0}/cli_saved.sqlite' >/dev/null 2>&1",
            dir, cli);
        IM_CHECK_EQ(std::system(cmd.c_str()), 0);
        for (int i = 0; i < 300 && !has(); ++i)
            ctx->SleepNoSkip(0.02f, 0.02f);
        IM_CHECK(has());
        for (const auto& d : std::vector(app.getDatabases()))
            if (d->getConnectionInfo().name == "cli_saved.sqlite") {
                app.getAppState()->deleteConnection(d->getConnectionId());
                app.removeDatabase(d);
            }
        ctx->Yield(2);
    };

    // test: a workspace switched back to shows what another process saved while it was hidden
    t = IM_REGISTER_TEST(engine, "Sidebar", "Hidden workspace catches up");
    t->TestFunc = [](ImGuiTestContext* ctx) {
        auto& app = Application::getInstance();
        const int home = app.getCurrentWorkspaceId();
        const auto has = [&] {
            for (const auto& d : app.getDatabases())
                if (d->getConnectionInfo().name == "while_away.sqlite")
                    return true;
            return false;
        };
        Workspace other;
        other.name = "Elsewhere";
        const int away = app.getAppState()->saveWorkspace(other);
        IM_CHECK(away > 0);
        app.setCurrentWorkspace(away);
        ctx->Yield(2);
        int id = 0;
        {
            AppState agent; // its own connections, as another process
            IM_CHECK(agent.initialize());
            SavedConnection conn;
            conn.connectionInfo.type = DatabaseType::SQLITE;
            conn.connectionInfo.name = "while_away.sqlite";
            conn.connectionInfo.path = ":memory:";
            conn.workspaceId = home;
            id = agent.saveConnection(conn);
            IM_CHECK(id > 0);
        }
        ctx->SleepNoSkip(1.5f, 0.05f); // the change lands while this workspace is hidden
        app.setCurrentWorkspace(home);
        for (int i = 0; i < 300 && !has(); ++i)
            ctx->SleepNoSkip(0.02f, 0.02f);
        IM_CHECK(has());
        app.getAppState()->deleteConnection(id);
        for (const auto& d : std::vector(app.getDatabases()))
            if (d->getConnectionId() == id)
                app.removeDatabase(d);
        (void)app.getAppState()->deleteWorkspace(away);
        ctx->Yield(2);
    };

    // test: sidebar shows database connections
    t = IM_REGISTER_TEST(engine, "Sidebar", "Show Database List");
    t->TestFunc = [](ImGuiTestContext* ctx) {
        auto& app = Application::getInstance();

        // ensure sidebar is visible
        app.setSidebarVisible(true);
        ctx->Yield();

        // create test database
        auto testDb = createTestDatabase("TestDB");
        IM_CHECK(testDb != nullptr);

        // add database to application
        app.addDatabase(testDb);
        ctx->Yield(2); // wait for UI to update

        // verify database appears in the list
        auto& databases = app.getDatabases();
        IM_CHECK(databases.size() >= 1);

        // cleanup
        app.removeDatabase(testDb);
        ctx->Yield();
    };

    // test: database selection
    t = IM_REGISTER_TEST(engine, "Sidebar", "Select Database");
    t->TestFunc = [](ImGuiTestContext* ctx) {
        auto& app = Application::getInstance();

        // ensure sidebar is visible
        app.setSidebarVisible(true);
        ctx->Yield();

        // create test database
        auto testDb = createTestDatabase("SelectTestDB");
        IM_CHECK(testDb != nullptr);

        // add database to application
        app.addDatabase(testDb);
        ctx->Yield(2);

        // select database
        app.setSelectedDatabase(testDb);
        ctx->Yield();

        // verify selection
        auto selectedDb = app.getSelectedDatabase();
        IM_CHECK(selectedDb != nullptr);
        IM_CHECK(selectedDb == testDb);

        // cleanup
        app.clearSelectedDatabase();
        app.removeDatabase(testDb);
        ctx->Yield();
    };

    // test: sidebar expands/collapses tree nodes
    t = IM_REGISTER_TEST(engine, "Sidebar", "Expand Tree Nodes");
    t->TestFunc = [](ImGuiTestContext* ctx) {
        auto& app = Application::getInstance();

        // ensure sidebar is visible
        app.setSidebarVisible(true);
        ctx->Yield();

        // create test database with some data
        auto testDb = createTestDatabase("TreeTestDB");
        IM_CHECK(testDb != nullptr);

        // connect and create a table
        if (auto sqliteDb = std::dynamic_pointer_cast<FileDatabase>(testDb)) {
            sqliteDb->executeQuery("CREATE TABLE test_table (id INTEGER PRIMARY KEY, name TEXT)");
        }

        // table loading is async now; kick it off and let the frames below pump it
        if (auto sqliteDb = std::dynamic_pointer_cast<FileDatabase>(testDb)) {
            sqliteDb->startTablesLoadAsync(true);
        }

        // add database to application
        app.addDatabase(testDb);
        ctx->Yield(3); // wait for async loading

        // "Databases" is the sidebar window; the connection row is keyed on its pointer
        ctx->SetRef("Databases");
        ctx->ItemOpen(std::format("**/###db_{:p}", static_cast<const void*>(testDb.get())).c_str());
        ctx->Yield();

        // cleanup
        app.removeDatabase(testDb);
        ctx->Yield();
    };

    // test: SQLite connection dialog flow
    t = IM_REGISTER_TEST(engine, "Sidebar", "SQLite Connection Dialog");
    t->TestFunc = [](ImGuiTestContext* ctx) {
        auto& app = Application::getInstance();

        // ensure sidebar is visible
        app.setSidebarVisible(true);
        ctx->Yield();

        // test the connection dialog workflow
        // 1. Verify we can open the connection dialog (simulated)
        // 2. Select SQLite option
        // 3. Verify path input field exists
        // 4. Verify browse button exists
        // 5. Verify connect button exists

        // note: actual button clicking would require finding the buttons
        // in the UI hierarchy, which depends on ImGui IDs
        // for now, we just verify the app doesn't crash during rendering
        ctx->Yield(5);

        IM_CHECK(true); // basic rendering stability check
    };

    // test: multiple databases in sidebar
    t = IM_REGISTER_TEST(engine, "Sidebar", "Multiple Databases");
    t->TestFunc = [](ImGuiTestContext* ctx) {
        auto& app = Application::getInstance();

        // ensure sidebar is visible
        app.setSidebarVisible(true);
        ctx->Yield();

        // create multiple test databases
        auto db1 = createTestDatabase("Database1");
        auto db2 = createTestDatabase("Database2");
        auto db3 = createTestDatabase("Database3");

        IM_CHECK(db1 != nullptr);
        IM_CHECK(db2 != nullptr);
        IM_CHECK(db3 != nullptr);

        // add all databases
        app.addDatabase(db1);
        app.addDatabase(db2);
        app.addDatabase(db3);
        ctx->Yield(3);

        // verify all databases are in the list
        auto& databases = app.getDatabases();
        IM_CHECK(databases.size() >= 3);

        // verify we can find each database
        size_t idx1 = app.findDatabaseIndex(db1);
        size_t idx2 = app.findDatabaseIndex(db2);
        size_t idx3 = app.findDatabaseIndex(db3);

        IM_CHECK(idx1 != SIZE_MAX);
        IM_CHECK(idx2 != SIZE_MAX);
        IM_CHECK(idx3 != SIZE_MAX);

        // cleanup
        app.removeDatabase(db1);
        app.removeDatabase(db2);
        app.removeDatabase(db3);
        ctx->Yield();
    };

    // test: workspace switching
    t = IM_REGISTER_TEST(engine, "Sidebar", "Workspace Switching");
    t->TestFunc = [](ImGuiTestContext* ctx) {
#ifdef __APPLE__
        // createWorkspace refreshes the titlebar dropdown (NSButton sizeToFit), which
        // deadlocks on SwiftUI's graph lock when called from inside a test frame
        ctx->LogWarning("skipped on macOS: titlebar refresh deadlocks mid-frame");
        return;
#endif
        auto& app = Application::getInstance();

        // get current workspace
        int currentWorkspace = app.getCurrentWorkspaceId();
        IM_CHECK(currentWorkspace >= 1);

        // create new workspace
        int newWorkspaceId = app.createWorkspace("Test Workspace", "Test workspace for UI testing");
        IM_CHECK(newWorkspaceId > 0);
        ctx->Yield();

        // switch to new workspace
        app.setCurrentWorkspace(newWorkspaceId);
        ctx->Yield(2);

        // verify workspace changed
        IM_CHECK(app.getCurrentWorkspaceId() == newWorkspaceId);

        // switch back to original workspace
        app.setCurrentWorkspace(currentWorkspace);
        ctx->Yield();

        // cleanup - delete test workspace
        app.deleteWorkspace(newWorkspaceId);
        ctx->Yield();
    };

    // test: sidebar renders without crashing
    t = IM_REGISTER_TEST(engine, "Sidebar", "Basic Rendering");
    t->TestFunc = [](ImGuiTestContext* ctx) {
        auto& app = Application::getInstance();

        // ensure sidebar is visible
        app.setSidebarVisible(true);

        // render several frames
        for (int i = 0; i < 10; i++) {
            ctx->Yield();
        }

        // if we got here without crashing, test passes
        IM_CHECK(true);
    };

    // settings has no close button: esc dismisses it
    t = IM_REGISTER_TEST(engine, "Settings", "Esc Closes");
    t->TestFunc = [](ImGuiTestContext* ctx) {
        SettingsDialog::instance().open();
        ctx->Yield(3);
        IM_CHECK(ImGui::IsPopupOpen("Settings", ImGuiPopupFlags_AnyPopupId));
        ctx->KeyPress(ImGuiKey_Escape);
        ctx->Yield(3);
        IM_CHECK(!ImGui::IsPopupOpen("Settings", ImGuiPopupFlags_AnyPopupId));
    };

    // manage license is an imgui modal over the settings; esc closes only it
    t = IM_REGISTER_TEST(engine, "Settings", "License dialog");
    t->TestFunc = [](ImGuiTestContext* ctx) {
        SettingsDialog::instance().open();
        ctx->Yield(3);
        ctx->ItemClick("//Settings/Manage License...");
        ctx->Yield(3);
        // AnyPopupId ignores the name, so look at the window
        auto shown = [] {
            const ImGuiWindow* w = ImGui::FindWindowByName("Manage License");
            return w && w->WasActive;
        };
        IM_CHECK(shown());
        ctx->KeyPress(ImGuiKey_Escape);
        ctx->Yield(3);
        IM_CHECK(!shown());
        IM_CHECK(ImGui::IsPopupOpen("Settings", ImGuiPopupFlags_AnyPopupId));
        ctx->KeyPress(ImGuiKey_Escape);
        ctx->Yield(3);
    };

    // imgui alerts: buttons run their callback, return never picks a destructive one
    t = IM_REGISTER_TEST(engine, "Alert", "Buttons and keys");
    t->TestFunc = [](ImGuiTestContext* ctx) {
        static int pressed;
        pressed = 0;
        auto show = [] {
            Alert::show("Drop it?", "Gone for good.",
                        {{"Cancel", [] { pressed = 1; }, AlertButton::Style::Cancel},
                         {"Drop", [] { pressed = 2; }, AlertButton::Style::Destructive}});
        };
        show();
        ctx->Yield(3);
        ctx->KeyPress(ImGuiKey_Enter);
        ctx->Yield(3);
        IM_CHECK_EQ(pressed, 0);
        ctx->ItemClick("//Drop it?###imshell_alert/Drop");
        ctx->Yield(3);
        IM_CHECK_EQ(pressed, 2);
        show();
        ctx->Yield(3);
        ctx->KeyPress(ImGuiKey_Escape);
        ctx->Yield(3);
        IM_CHECK_EQ(pressed, 1);
    };

    // an alert opened over settings stacks on it instead of closing it
    t = IM_REGISTER_TEST(engine, "Alert", "Over settings");
    t->TestFunc = [](ImGuiTestContext* ctx) {
        SettingsDialog::instance().open();
        ctx->Yield(3);
        Alert::show("Heads up");
        ctx->Yield(3);
        ctx->ItemClick("//Heads up###imshell_alert/OK");
        ctx->Yield(3);
        const ImGuiWindow* settings = ImGui::FindWindowByName("Settings");
        IM_CHECK(settings && settings->WasActive);
        ctx->KeyPress(ImGuiKey_Escape);
        ctx->Yield(3);
    };

    // a validator error keeps the prompt open; a valid value confirms it
    t = IM_REGISTER_TEST(engine, "Alert", "Input prompt");
    t->TestFunc = [](ImGuiTestContext* ctx) {
        static std::string confirmed;
        confirmed.clear();
        InputDialog::show(
            "Rename", "New name:", "", "Rename",
            [](const std::string& v) {
                confirmed = v;
                return std::string();
            },
            nullptr, [](const std::string& v) { return v.empty() ? std::string("Required") : ""; });
        ctx->Yield(3);
        ctx->ItemClick("//Rename###imshell_alert/Rename");
        ctx->Yield(3);
        IM_CHECK(confirmed.empty());
        // types and presses return, which confirms
        ctx->ItemInputValue("//Rename###imshell_alert/##value", "orders");
        ctx->Yield(3);
        IM_CHECK_EQ(confirmed, std::string("orders"));
    };
}
