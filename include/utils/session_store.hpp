#pragma once

#include "utils/saved_tab.hpp"
#include <condition_variable>
#include <cstdint>
#include <filesystem>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

struct sqlite3;

// the open tabs of each workspace and their unsaved text, in ~/.dearsql/session.db.
// device-local on purpose (never the synced store). every write runs on one
// background thread, batched about 300 ms after the last change, so the ui thread
// only copies what changed
class SessionStore {
public:
    explicit SessionStore(const std::filesystem::path& file);
    ~SessionStore(); // writes what is pending
    SessionStore(const SessionStore&) = delete;
    SessionStore& operator=(const SessionStore&) = delete;

    [[nodiscard]] bool isOpen() const {
        return db_ != nullptr;
    }

    // ui thread, at launch or a workspace switch: the tabs in order, with their drafts
    std::vector<SavedTab> load(int workspace, std::int64_t* activeKey = nullptr);
    std::int64_t newKey();

    // replaces the workspace's tab list (draft fields ignored); a tab missing from it
    // loses its draft
    void saveTabs(int workspace, std::vector<SavedTab> tabs, std::int64_t activeKey);
    // nullopt drops the draft (saved, or emptied)
    void saveDraft(std::int64_t key, std::optional<std::string> text);
    // blocks until everything queued is on disk
    void flush();

    // crash guard, asked once per launch: true when the last launch began restoring and
    // never confirmed it came through (beginRestore ... restoreSucceeded)
    bool takeLastRestoreCrashed() {
        return std::exchange(lastRestoreCrashed_, false);
    }
    void beginRestore();
    void restoreSucceeded();

private:
    struct TabList {
        std::vector<SavedTab> tabs;
        std::int64_t activeKey = 0;
    };
    void writerLoop();
    void write(std::map<int, TabList>& tabs,
               std::map<std::int64_t, std::optional<std::string>>& drafts,
               std::optional<bool> restoring);
    void exec(const char* sql);

    sqlite3* db_ = nullptr;
    std::string key_; // seals drafts (aes-256-gcm); empty: drafts are not kept
    std::int64_t nextKey_ = 1;
    bool lastRestoreCrashed_ = false;

    std::mutex mutex_;
    std::condition_variable wake_;
    std::condition_variable idle_;
    std::map<int, TabList> pendingTabs_;
    std::map<std::int64_t, std::optional<std::string>> pendingDrafts_;
    std::optional<bool> pendingRestoring_;
    bool writing_ = false;
    bool flushNow_ = false;
    bool stop_ = false;
    std::thread writer_;
};
