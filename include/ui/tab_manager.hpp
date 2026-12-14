#pragma once

#include "app_state.hpp"
#include "imgui.h"
#include "ui/tab/tab.hpp"
#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

class IDatabaseNode;
class MongoDBDatabaseNode;
class PostgresSchemaNode;
class RedisDatabase;
class FileDatabase;
class DatabaseInterface;
namespace dearsql {
    struct Table;
    struct Routine;
} // namespace dearsql
using dearsql::Routine;
using dearsql::Table;

class TabManager {
public:
    TabManager() = default;
    ~TabManager() = default;

    // Tab management
    void addTab(const std::shared_ptr<Tab>& tab);
    void removeTab(const std::shared_ptr<Tab>& tab);
    void closeTab(std::uint64_t id);
    void closeAllTabs();
    void closeTabsForDatabase(DatabaseInterface* db);
    // tabs on `node` or on a node under it (a schema of a database)
    void closeTabsForNode(const IDatabaseNode* node);
    // a node its owner is destroying: tabs on it close first. mid-render the
    // close (and the node) wait until the tab loop is done with its iterator
    void retireNode(std::unique_ptr<IDatabaseNode> node);

    // Tab queries
    [[nodiscard]] bool hasTabId(std::uint64_t id) const;
    [[nodiscard]] bool hasTabTitle(const std::string& title) const;
    bool isEmpty() const {
        return tabs.empty();
    }
    size_t getTabCount() const {
        return tabs.size();
    }
    [[nodiscard]] std::string getPreferredTabWindowNameForDocking() const;
    void preserveFocusedTabForLayoutRebuild();

    const std::vector<std::shared_ptr<Tab>>& getTabs() const {
        return tabs;
    }

    // Tab creation helpers (unified interface)
    std::shared_ptr<Tab> createSQLEditorTab(const std::string& name, IDatabaseNode* node,
                                            const std::string& schemaName = "");
    std::shared_ptr<Tab> createSQLEditorTabFromQuery(IDatabaseNode* node, const SqlScript& script);

    std::shared_ptr<Tab> createTableViewerTab(IDatabaseNode* node, const Table& table);

    std::shared_ptr<Tab> createTableEditorTab(IDatabaseNode* node, const std::string& schema = "");
    std::shared_ptr<Tab> createTableEditorTab(IDatabaseNode* node, const Table& table,
                                              const std::string& schema = "");

    std::shared_ptr<Tab> createDiagramTab(IDatabaseNode* node);

    std::shared_ptr<Tab> createMongoEditorTab(MongoDBDatabaseNode* node);

    std::shared_ptr<Tab> createRedisCommandEditorTab(RedisDatabase* db);
    std::shared_ptr<Tab> createRedisKeyViewerTab(RedisDatabase* db, const std::string& pattern,
                                                 int dbIndex);
    std::shared_ptr<Tab> createRedisPubSubTab(RedisDatabase* db);

    std::shared_ptr<Tab> createCsvEditorTab(const std::string& filePath);
    // one tab per workbook; a sheet viewer opens there on that sheet
    std::shared_ptr<Tab> createWorkbookTab(FileDatabase* file, const std::string& sheet = "");
    // one tab per bucket of a connection; focuses it when already open
    std::shared_ptr<Tab> createS3BrowserTab(const std::shared_ptr<class S3Database>& db,
                                            const std::string& bucket);

    std::shared_ptr<Tab> createRoutineViewerTab(IDatabaseNode* node, const Routine& routine);

    std::shared_ptr<Tab> createSQLiteSequenceViewerTab(FileDatabase* db,
                                                       const std::string& sequenceName);

    // a fresh chat, or the tab already showing `session`
    std::shared_ptr<Tab> createAIChatTab(const std::shared_ptr<DatabaseInterface>& db,
                                         const AiSession* session = nullptr);
    // agents stream while their tab is hidden
    void tickChatTabs();
    void forgetChatSession(int sessionId);

    std::shared_ptr<Tab> createPostgresSequenceViewerTab(PostgresSchemaNode* schema,
                                                         const std::string& sequenceName);

    // UI rendering
    void renderTabs();
    // cmd/ctrl+p; drawn even with no tabs open
    void renderOpenQuickly();
    static void renderEmptyState();

    // run after the tab render loop finishes. anything that adds or removes a tab
    // from inside a tab's own render must go through here: renderTabs() holds an
    // iterator into `tabs` while it renders, and pushing to the vector there
    // invalidates it
    void deferAfterRender(std::function<void()> action);

    // session restore (utils/session_store.hpp). syncSession runs every frame and only
    // queues what changed: the tab list when a tab opens, closes, renames or rebinds, a
    // draft when its text changes; the store writes it off the ui thread
    void syncSession();
    // the workspace's saved tabs, without connecting anything; openSaved false only
    // starts saving the tabs already open
    void restoreSession(int workspace, bool openSaved = true);
    // save now and stop saving until the next restoreSession: the tabs are about to close
    // for a workspace switch or quit, which must not read as the user closing them
    void suspendSession();
    // swap a tab for another in place: same window, position and session key
    void replaceTab(std::uint64_t id, const std::shared_ptr<Tab>& tab);
    // the frames right after a restore, while docking still picks which tab shows: a
    // restored tab drawn now may not be the one the user sees, so it waits
    [[nodiscard]] bool restoreSettling() const {
        return restoreFocusFrames_ > 0;
    }

private:
    enum class CloseAction { None, CloseAll, CloseOthers, CloseLeft, CloseRight };

    [[nodiscard]] std::shared_ptr<Tab> findTabById(std::uint64_t id) const;
    void requestTabFocus(std::uint64_t id);
    void registerOpenedTab(const std::shared_ptr<Tab>& tab);
    void clearTabState(std::uint64_t id);
    void pruneTabState();
    void renderTabSwitcher();

    std::vector<std::shared_ptr<Tab>> tabs;
    CloseAction pendingCloseAction = CloseAction::None;
    std::uint64_t pendingCloseTargetId_ = 0;
    std::uint64_t activeTabId_ = 0;
    std::uint64_t pendingFocusTabId_ = 0;
    std::vector<std::function<void()>> deferredActions_;
    bool renderingTabs_ = false;
    // ctrl+tab: tabs most recent first, and the entry picked while the modifier is held
    std::vector<std::uint64_t> recentTabs_;
    int switcherIndex_ = -1;
    ImGuiKeyChord switcherNext_ = 0, switcherPrev_ = 0;
    // cmd/ctrl+p: fuzzy jump to a loaded table or view
    char openQuicklyQuery_[256] = {};
    int openQuicklyIndex_ = 0;
    std::string generateSQLEditorName() const;

    int sessionWorkspace_ = -1; // -1: not saving
    std::uint64_t sessionSignature_ = 0;
    std::unordered_map<std::int64_t, std::uint64_t> draftSeen_;
    std::optional<std::chrono::steady_clock::time_point> restoreConfirmAt_;
    // docking a new window selects it in its first frames: focus the saved tab again then
    std::uint64_t restoreFocus_ = 0;
    int restoreFocusFrames_ = 0;
    std::shared_ptr<Tab> makeRestoredTab(const SavedTab& saved);
};
