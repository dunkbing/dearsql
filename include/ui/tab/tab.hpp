#pragma once

#include "utils/saved_tab.hpp"
#include <cstdint>
#include <optional>
#include <string>

enum class TabType {
    SQL_EDITOR,
    TABLE_VIEWER,
    TABLE_EDITOR,
    DIAGRAM,
    REDIS_EDITOR,
    REDIS_KEY_VIEWER,
    REDIS_PUBSUB,
    MONGO_EDITOR,
    CSV_EDITOR,
    ROUTINE_VIEWER,
    SQLITE_SEQUENCE_VIEWER,
    POSTGRES_SEQUENCE_VIEWER,
    AI_CHAT,
    S3_BROWSER,
    WORKBOOK
};

class Tab {
public:
    Tab(std::string name, TabType type);
    virtual ~Tab() = default;

    // Common properties
    [[nodiscard]] std::uint64_t getId() const {
        return id_;
    }
    [[nodiscard]] const std::string& getName() const {
        return name;
    }
    void setName(const std::string& newName) {
        name = newName;
        refreshWindowName();
        touchSession();
    }
    [[nodiscard]] const std::string& getWindowName() const {
        return windowName_;
    }
    [[nodiscard]] TabType getType() const {
        return type;
    }
    [[nodiscard]] bool isOpen() const {
        return open;
    }
    void setOpen(const bool isOpen) {
        open = isOpen;
    }
    [[nodiscard]] virtual bool hasUnsavedChanges() const {
        return false;
    }
    // a tab with its own bottom bar (pagination, status, buttons) gets the full height; the
    // rest stop themes::bottomBarHeight() short, where the fps counter sits
    [[nodiscard]] virtual bool hasBottomBar() const {
        return false;
    }

    // Virtual method for rendering tab content
    virtual void render() = 0;

    // restored after a restart (TabManager::syncSession): the key stays with the tab
    // across launches; sessionState() nullopt keeps the tab out of the session
    std::int64_t sessionKey = 0;
    // a restored placeholder's id and key: same window, so the same dock slot and position
    void takeIdentity(const Tab& from) {
        id_ = from.id_;
        sessionKey = from.sessionKey;
        refreshWindowName();
    }
    [[nodiscard]] virtual std::optional<SavedTab> sessionState() const {
        return std::nullopt;
    }
    // bumped whenever sessionState() would change, so the manager only rebuilds then
    [[nodiscard]] std::uint64_t sessionRevision() const {
        return sessionRevision_;
    }
    // unsaved text: nullopt when there is none; the revision bumps with every change
    [[nodiscard]] virtual std::uint64_t draftRevision() const {
        return 0;
    }
    [[nodiscard]] virtual std::optional<std::string> draft() const {
        return std::nullopt;
    }

protected:
    void touchSession() {
        ++sessionRevision_;
    }
    void refreshWindowName();
    void requestClose() {
        open = false;
    }

private:
    std::uint64_t id_ = 0;
    std::string name;
    std::string windowName_;
    TabType type;
    bool open = true;
    std::uint64_t sessionRevision_ = 0;
};
