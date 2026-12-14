#include "ui/db_sidebar.hpp"
#include "IconsFontAwesome6.h"
#include "application.hpp"
#include "database/cassandra.hpp"
#include "database/db_interface.hpp"
#include "database/ddl_utils.hpp"
#include "database/file_database.hpp"
#include "database/mongodb.hpp"
#include "database/mssql.hpp"
#include "database/mysql.hpp"
#include "database/oracle.hpp"
#include "database/oracle/oracle_client_installer.hpp"
#include "database/postgresql.hpp"
#include "database/redis.hpp"
#include "database/s3.hpp"
#include "imgui.h"
#include "imgui_internal.h"
#include "imshell/button.hpp"
#include "imshell/menu.hpp"
#include "imshell/spinner.hpp"
#include "themes.hpp"
#include "ui/alert.hpp"
#include "ui/connection_dialog.hpp"
#include "ui/create_database_dialog.hpp"
#include "ui/database_node.hpp"
#include "ui/env_tag.hpp"
#include "ui/input_dialog.hpp"
#include "ui/query_history.hpp"
#include "ui/schema_compare.hpp"
#include "utils/file_dialog.hpp"
#include "utils/texture_manager.hpp"
#include <algorithm>
#include <chrono>
#include <filesystem>
#include <format>
#include <memory>
#include <ranges>
#include <spdlog/spdlog.h>
#if defined(_WIN32) && !defined(DEARSQL_MOBILE)
#include <windows.h>
#include <shellapi.h>
#endif

namespace {
    // the assistant (agents, chats) is desktop only for now
#ifdef DEARSQL_MOBILE
    constexpr bool kAssistant = false;
#else
    constexpr bool kAssistant = true;
#endif

    // opens the csv file in the editor; the connection's DuckDB view is for SQL only
    void openCsvData(FileDatabase* fileDb) {
        if (!fileDb) {
            return;
        }
        Application::getInstance().getTabManager()->createCsvEditorTab(fileDb->getPath());
    }

#ifndef DEARSQL_MOBILE
#if defined(__APPLE__)
    constexpr const char* kRevealLabel = "Show in Finder";
#elif defined(_WIN32)
    constexpr const char* kRevealLabel = "Show in Explorer";
#else
    constexpr const char* kRevealLabel = "Open Containing Folder";
#endif

    // selects the file in the os file manager (linux: opens its folder)
    void revealInFileManager(const std::string& rawPath) {
        // a typed path can be bare ("local.db"): its parent would be empty
        std::error_code ec;
        const auto absPath = std::filesystem::absolute(
            std::filesystem::path(std::u8string(rawPath.begin(), rawPath.end())), ec);
        const auto u8 = absPath.u8string();
        const std::string path = ec ? rawPath : std::string(u8.begin(), u8.end());
#if defined(_WIN32)
        const auto wpath = std::filesystem::path(std::u8string(path.begin(), path.end())).wstring();
        const std::wstring args = L"/select,\"" + wpath + L"\"";
        ShellExecuteW(nullptr, L"open", L"explorer.exe", args.c_str(), nullptr, SW_SHOWNORMAL);
#else
        // single-quoted for sh, so a path can't inject a command
        const auto quote = [](const std::string& s) {
            std::string q = "'";
            for (const char c : s)
                q += c == '\'' ? std::string("'\\''") : std::string(1, c);
            return q + "'";
        };
#if defined(__APPLE__)
        std::system(("open -R " + quote(path)).c_str());
#else
        const auto dir = std::filesystem::path(path).parent_path().string();
        std::system(("xdg-open " + quote(dir) + " >/dev/null 2>&1 &").c_str());
#endif
#endif
    }
#endif
} // namespace

DatabaseHierarchy* DatabaseSidebarNew::getHierarchy(const std::shared_ptr<DatabaseInterface>& db) {
    if (!db) {
        return nullptr;
    }

    auto it = hierarchyCache.find(db.get());
    if (it != hierarchyCache.end()) {
        return it->second.get();
    }

    // Create new hierarchy if not found (shouldn't happen if syncHierarchyCache is called)
    auto [inserted, success] =
        hierarchyCache.emplace(db.get(), std::make_unique<DatabaseHierarchy>(db));
    return inserted->second.get();
}

void DatabaseSidebarNew::processDumpOperations() {
    for (const auto& hierarchy : hierarchyCache | std::views::values) {
        if (hierarchy) {
            hierarchy->processDumpOperations();
        }
    }
}

bool DatabaseSidebarNew::hasRunningSqlDump() const {
    return std::ranges::any_of(hierarchyCache, [](const auto& entry) {
        return entry.second && entry.second->hasRunningSqlDump();
    });
}

void DatabaseSidebarNew::showConnectionDialog() {
    auto& app = Application::getInstance();
    if (!app.canAddConnection()) {
        Alert::show(
            "Connection Limit Reached",
            "You have reached the free tier's connection limit. Activate a license to add more.");
        return;
    }
    ConnectionDialog::instance().show(&app);
}

void DatabaseSidebarNew::renderEmpty() {
    const auto& app = Application::getInstance();
    const auto& colors = app.getCurrentColors();
    ImGui::PushStyleColor(ImGuiCol_Text, colors.mutedForeground);
    ImGui::TextWrapped("No databases connected");
    ImGui::Spacing();
#ifdef DEARSQL_MOBILE
    ImGui::PopStyleColor();
    if (imshell::IconLabelButton(ICON_FA_PLUS, "Add Connection", imshell::ButtonVariant::Primary))
        showConnectionDialog();
#else
    ImGui::TextWrapped("Right-click here to add a new database connection");
    ImGui::PopStyleColor();
#endif

    if (ImGui::IsWindowHovered() && ImGui::IsMouseClicked(ImGuiMouseButton_Right)) {
        ImGui::OpenPopup("AddDatabasePopup");
    }

    if (imshell::BeginMenuPopup("AddDatabasePopup")) {
        ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing,
                            ImVec2(Theme::Spacing::M, Theme::Spacing::M));
        if (ImGui::MenuItem("Add Database Connection")) {
            spdlog::debug("Opening database connection dialog");
            showConnectionDialog();
        }
        ImGui::Separator();
        if (ImGui::MenuItem(ICON_FA_FILE_CSV " Open CSV File...")) {
            FileDialog::openCSVFile(
                [](const std::string& path) { Application::getInstance().openFile(path); });
        }
#ifndef DEARSQL_MOBILE
        if (ImGui::MenuItem(ICON_FA_FILE_EXCEL " Open Excel File...")) {
            FileDialog::openExcelFile(
                [](const std::string& path) { Application::getInstance().openFile(path); });
        }
#endif
        ImGui::PopStyleVar();
        ImGui::EndPopup();
    }
}

void DatabaseSidebarNew::syncHierarchyCache(
    const std::vector<std::shared_ptr<DatabaseInterface>>& databases) {
    std::erase_if(hierarchyCache, [&](const auto& entry) {
        return std::ranges::none_of(databases,
                                    [&](const auto& db) { return db.get() == entry.first; });
    });
}

using env_tag::groupKey;

void DatabaseSidebarNew::applyEnvTag(int connectionId, const std::string& tag) {
    auto& app = Application::getInstance();
    for (const auto& db : app.getDatabases()) {
        if (!db || db->getConnectionId() != connectionId) {
            continue;
        }
        auto info = db->getConnectionInfo();
        // Same-group drops are a no-op. Compare with the same rule the sidebar
        // groups by (case-insensitive), so dropping onto the group's own header
        // does not silently normalise a case-variant tag to the group's first-
        // seen spelling.
        if (groupKey(info.envTag) == groupKey(tag)) {
            return;
        }
        const AppState* state = app.getAppState();
        if (!state || !state->updateConnectionEnvTag(connectionId, tag)) {
            spdlog::error("Failed to persist env_tag change for connection {}", connectionId);
            return;
        }
        info.envTag = tag;
        db->setConnectionInfo(info);
        return;
    }
}

void DatabaseSidebarNew::renderGroupedDatabaseNodes(
    const std::vector<std::shared_ptr<DatabaseInterface>>& databases) {
    // group order follows first appearance, so the list does not reshuffle
    // when a connection is renamed
    std::vector<std::pair<std::string, std::vector<std::shared_ptr<DatabaseInterface>>>> groups;
    std::vector<std::shared_ptr<DatabaseInterface>> ungrouped;

    for (const auto& db : databases) {
        if (!db) {
            continue;
        }
        const std::string& tag = db->getConnectionInfo().envTag;
        if (tag.empty()) {
            ungrouped.push_back(db);
            continue;
        }
        const std::string key = groupKey(tag);
        auto it = std::ranges::find_if(groups, [&key](const auto& g) { return g.first == key; });
        if (it == groups.end()) {
            groups.emplace_back(key, std::vector{db});
        } else {
            it->second.push_back(db);
        }
    }

    // nothing is tagged: render exactly as before, with no headers to explain
    if (groups.empty()) {
        for (const auto& db : ungrouped) {
            renderDatabaseNode(db);
        }
        return;
    }

    // getSetting is a SQLite query, so the persisted state is read once per key
    // and held in memory; only a toggle writes back
    auto isOpen = [this](const std::string& key) {
        if (const auto it = groupOpenCache_.find(key); it != groupOpenCache_.end()) {
            return it->second;
        }
        const AppState* appState = Application::getInstance().getAppState();
        const bool open =
            !appState || appState->getSetting("sidebar_group_open_" + key, "1") != "0";
        groupOpenCache_.emplace(key, open);
        return open;
    };

    auto setOpen = [this](const std::string& key, bool open) {
        groupOpenCache_[key] = open;
        if (const AppState* appState = Application::getInstance().getAppState()) {
            appState->setSetting("sidebar_group_open_" + key, open ? "1" : "0");
        }
    };

    auto renderGroup = [&](const std::string& key, const std::string& label,
                           const std::string& targetTag,
                           const std::vector<std::shared_ptr<DatabaseInterface>>& members) {
        const bool wasOpen = isOpen(key);
        ImGui::SetNextItemOpen(wasOpen, ImGuiCond_Always);
        const bool open = ImGui::CollapsingHeader(
            std::format("{} ({})###group_{}", label, members.size(), key).c_str());
        // Accept a connection dropped onto the header row: reassigns its env_tag
        // to the string this group persists under (empty for UNGROUPED).
        if (ImGui::BeginDragDropTarget()) {
            if (const auto* payload = ImGui::AcceptDragDropPayload("DEARSQL_CONNECTION")) {
                const int connId = *static_cast<const int*>(payload->Data);
                applyEnvTag(connId, targetTag);
            }
            ImGui::EndDragDropTarget();
        }
        if (open != wasOpen) {
            setOpen(key, open);
        }
        if (open) {
            for (const auto& db : members) {
                renderDatabaseNode(db);
            }
        }
    };

    for (const auto& [key, members] : groups) {
        const std::string& originalTag = members.front()->getConnectionInfo().envTag;
        renderGroup(key, ddl_utils::toUpper(originalTag), originalTag, members);
    }

    if (!ungrouped.empty()) {
        // Distinct from any groupKey() output so a real tag "none" would not
        // collide on the CollapsingHeader ID or the persisted open-state key.
        renderGroup("__ungrouped__", "UNGROUPED", "", ungrouped);
    }
}

void DatabaseSidebarNew::renderStructure() {
    auto& app = Application::getInstance();

    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(2.0f, 5.0f));
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(0.0f, 2.0f));
    const auto& databases = app.getDatabases();

    syncHierarchyCache(databases);

    if (!databases.empty()) {
        // copy shared_ptrs so a removal during rendering doesn't invalidate the iterator
        const auto snapshot = databases;
        renderGroupedDatabaseNodes(snapshot);
    } else {
        renderEmpty();
    }

    // right-click on empty sidebar space
    if (ImGui::IsWindowHovered(ImGuiHoveredFlags_ChildWindows) &&
        ImGui::IsMouseClicked(ImGuiMouseButton_Right) && !ImGui::IsAnyItemHovered()) {
        ImGui::OpenPopup("SidebarContextMenu");
    }
    if (imshell::BeginMenuPopup("SidebarContextMenu")) {
        ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing,
                            ImVec2(Theme::Spacing::M, Theme::Spacing::M));
        if (ImGui::MenuItem("Add Database Connection")) {
            showConnectionDialog();
        }
        ImGui::Separator();
        if (ImGui::MenuItem(ICON_FA_FILE_CSV " Open CSV File...")) {
            FileDialog::openCSVFile(
                [](const std::string& path) { Application::getInstance().openFile(path); });
        }
#ifndef DEARSQL_MOBILE
        if (ImGui::MenuItem(ICON_FA_FILE_EXCEL " Open Excel File...")) {
            FileDialog::openExcelFile(
                [](const std::string& path) { Application::getInstance().openFile(path); });
        }
#endif
        ImGui::PopStyleVar();
        ImGui::EndPopup();
    }

    ImGui::PopStyleVar(2);
}

void DatabaseSidebarNew::renderHistory() {
    auto& app = Application::getInstance();
    const auto& colors = app.getCurrentColors();
    auto& history = QueryHistory::instance();

    const auto& entries = history.getEntries();
    if (entries.empty()) {
        ImGui::PushStyleColor(ImGuiCol_Text, colors.mutedForeground);
        ImGui::TextWrapped("No queries executed yet");
        ImGui::PopStyleColor();
        return;
    }

    // Calculate relative time
    auto formatRelativeTime = [](const std::chrono::system_clock::time_point& tp) -> std::string {
        const auto now = std::chrono::system_clock::now();
        const auto diff = std::chrono::duration_cast<std::chrono::seconds>(now - tp).count();

        if (diff < 60) {
            return "just now";
        }
        if (diff < 3600) {
            int mins = static_cast<int>(diff / 60);
            return std::format("{}m ago", mins);
        }
        if (diff < 86400) {
            int hours = static_cast<int>(diff / 3600);
            return std::format("{}h ago", hours);
        }
        int days = static_cast<int>(diff / 86400);
        return std::format("{}d ago", days);
    };

    auto getQueryTypeInfo = [&colors](QueryType type) -> std::pair<std::string, ImVec4> {
        switch (type) {
        case QueryType::Select:
            return {"SELECT", colors.primary};
        case QueryType::Insert:
            return {"INSERT", colors.success};
        case QueryType::Update:
            return {"UPDATE", colors.warning};
        case QueryType::Delete:
            return {"DELETE", colors.destructive};
        case QueryType::Create:
            return {"CREATE", colors.hues.purple};
        case QueryType::Alter:
            return {"ALTER", colors.hues.yellow};
        case QueryType::Drop:
            return {"DROP", colors.hues.red};
        default:
            return {"OTHER", colors.mutedForeground};
        }
    };

    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(Theme::Spacing::S, Theme::Spacing::S));
    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(4.0f, 2.0f));

    for (size_t i = 0; i < entries.size(); ++i) {
        const auto& entry = entries[i];
        const auto [typeLabel, typeColor] = getQueryTypeInfo(entry.type);

        ImGui::PushID(static_cast<int>(i));

        ImGui::PushStyleColor(ImGuiCol_Button, typeColor);
        ImGui::PushStyleColor(ImGuiCol_ButtonHovered, typeColor);
        ImGui::PushStyleColor(ImGuiCol_ButtonActive, typeColor);
        ImGui::PushStyleColor(ImGuiCol_Text, colors.background);
        imshell::SmallButton(typeLabel.c_str(), imshell::ButtonVariant::Custom);
        ImGui::PopStyleColor(4);

        ImGui::SameLine();

        const float availWidth = ImGui::GetContentRegionAvail().x - 30.0f;
        std::string displayQuery = entry.query;
        if (displayQuery.length() > 30) {
            displayQuery = displayQuery.substr(0, 27) + "...";
        }

        ImGui::PushStyleColor(ImGuiCol_Text, colors.foreground);
        if (ImGui::Selectable(displayQuery.c_str(), false, 0, ImVec2(availWidth, 0))) {
            // TODO: Could copy to clipboard or open in SQL editor
        }
        ImGui::PopStyleColor();

        if (ImGui::IsItemHovered()) {
            ImGui::BeginTooltip();
            ImGui::PushTextWrapPos(400.0f);
            ImGui::TextUnformatted(entry.query.c_str());
            ImGui::PopTextWrapPos();
            ImGui::EndTooltip();
        }

        if (imshell::BeginContextMenu("history_entry_menu")) {
            ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing,
                                ImVec2(Theme::Spacing::M, Theme::Spacing::M));
            if (ImGui::MenuItem("Copy to clipboard")) {
                ImGui::SetClipboardText(entry.query.c_str());
            }
            ImGui::PopStyleVar();
            ImGui::EndPopup();
        }

        ImGui::PushStyleColor(ImGuiCol_Text, colors.mutedForeground);
        std::string metaInfo = formatRelativeTime(entry.timestamp);
        if (entry.rowCount > 0) {
            metaInfo += std::format(" {} rows", entry.rowCount);
        }
        if (entry.durationMs > 0) {
            metaInfo += std::format(" {}ms", entry.durationMs);
        }
        ImGui::Text("%s %s", ICON_FA_CLOCK, metaInfo.c_str());
        ImGui::PopStyleColor();

        ImGui::PopID();
    }

    ImGui::PopStyleVar(2);
}

void DatabaseSidebarNew::renderHistoryToggleButton(float height) {
    const auto& colors = Application::getInstance().getCurrentColors();
    ImDrawList* drawList = ImGui::GetWindowDrawList();
    const ImVec2 btnMin = ImGui::GetCursorScreenPos();
    const float width = ImGui::GetContentRegionAvail().x;
    const ImVec2 btnMax(btnMin.x + width, btnMin.y + height);

    ImGui::InvisibleButton("##toggle_history", ImVec2(width, height));
    const bool hovered = ImGui::IsItemHovered();
    if (ImGui::IsItemClicked()) {
        historyPanelOpen = !historyPanelOpen;
    }
    if (hovered) {
        drawList->AddRectFilled(btnMin, btnMax, ImGui::GetColorU32(colors.accent));
    }
    drawList->AddLine(btnMin, ImVec2(btnMax.x, btnMin.y), ImGui::GetColorU32(colors.border),
                      1.0f);

    const std::string label =
        std::format("{} History", historyPanelOpen ? ICON_FA_CHEVRON_DOWN : ICON_FA_CHEVRON_UP);
    drawList->AddText(ImVec2(btnMin.x + Theme::Spacing::S,
                             btnMin.y + (height - ImGui::GetTextLineHeight()) * 0.5f),
                      ImGui::GetColorU32(hovered ? colors.foreground : colors.mutedForeground), label.c_str());
}

DatabaseSidebarNew::DatabaseSidebarNew() = default;
DatabaseSidebarNew::~DatabaseSidebarNew() = default;

void DatabaseSidebarNew::render() {
    auto& app = Application::getInstance();
    const auto& colors = app.getCurrentColors();

    ImGui::PushStyleVar(ImGuiStyleVar_PopupRounding, 0.0f);

    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(Theme::Spacing::M, 0.0f));
    ImGui::Begin("Databases", nullptr, ImGuiWindowFlags_NoScrollbar);
    ImGui::PopStyleVar();

    ImGui::PushStyleColor(ImGuiCol_Header,
                          ImVec4(colors.accent.x, colors.accent.y, colors.accent.z, 0.6f));
    ImGui::PushStyleColor(ImGuiCol_HeaderHovered,
                          ImVec4(colors.accent.x, colors.accent.y, colors.accent.z, 0.8f));
    ImGui::PushStyleColor(ImGuiCol_HeaderActive,
                          ImVec4(colors.primary.x, colors.primary.y, colors.primary.z, 0.3f));
    ImGui::PushStyleColor(ImGuiCol_PopupBg, colors.muted);

    // claw back the window's leading gap so the tree sits close under the titlebar
    ImGui::SetCursorPosY(ImGui::GetCursorPosY() - 8.0f);

    // databases fill the sidebar; the History toggle is a bar pinned at its bottom,
    // with the history list opening above it
    constexpr float historyHeight = 300.0f;
    const float barH = ImGui::GetFrameHeight();
    const float spacingY = ImGui::GetStyle().ItemSpacing.y;
    const float availableHeight = ImGui::GetContentRegionAvail().y;
    const float contentH = std::max(0.0f, availableHeight - barH - spacingY -
                                              (historyPanelOpen ? historyHeight + spacingY : 0.0f));

    ImGui::BeginChild("TabContent", ImVec2(0, contentH), ImGuiChildFlags_None,
                      ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
    renderDatabasesTab();
    ImGui::EndChild();

    if (historyPanelOpen) {
        ImGui::BeginChild("HistoryArea", ImVec2(0, historyHeight), ImGuiChildFlags_None,
                          ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
        renderHistoryPanel();
        ImGui::EndChild();
    }

    renderHistoryToggleButton(barH);

    ImGui::PopStyleColor(4);
    ImGui::End();

    ImGui::PopStyleVar(); // PopupRounding
}

void DatabaseSidebarNew::renderDatabasesTab() {
    const float sectionWidth = ImGui::GetContentRegionAvail().x;
    const float sectionHeight = ImGui::GetContentRegionAvail().y;

    const ImVec2 cursor = ImGui::GetCursorScreenPos();
    const bool structureHovered = ImGui::IsMouseHoveringRect(
        cursor, ImVec2(cursor.x + sectionWidth, cursor.y + sectionHeight));
    // gutter reserved only when scrollable; hide visuals when not hovered
    if (!structureHovered) {
        ImGui::PushStyleColor(ImGuiCol_ScrollbarBg, ImVec4(0, 0, 0, 0));
        ImGui::PushStyleColor(ImGuiCol_ScrollbarGrab, ImVec4(0, 0, 0, 0));
        ImGui::PushStyleColor(ImGuiCol_ScrollbarGrabHovered, ImVec4(0, 0, 0, 0));
        ImGui::PushStyleColor(ImGuiCol_ScrollbarGrabActive, ImVec4(0, 0, 0, 0));
    }
    ImGui::BeginChild("StructureSection", ImVec2(sectionWidth, sectionHeight), false, 0);
    renderStructure();
    ImGui::EndChild();
    if (!structureHovered) {
        ImGui::PopStyleColor(4);
    }
}

void DatabaseSidebarNew::renderHistoryPanel() {
    const auto& colors = Application::getInstance().getCurrentColors();
    auto& history = QueryHistory::instance();

    ImGui::BeginChild("HistoryContent", ImVec2(0, 0), false, ImGuiWindowFlags_NoScrollbar);
    {
        ImDrawList* historyDrawList = ImGui::GetWindowDrawList();
        const ImVec2 historyPanelPos = ImGui::GetWindowPos();
        const ImVec2 historyPanelSize = ImGui::GetWindowSize();
        historyDrawList->AddLine(historyPanelPos,
                                 ImVec2(historyPanelPos.x + historyPanelSize.x, historyPanelPos.y),
                                 ImGui::GetColorU32(colors.border), 1.0f);

        ImGui::Spacing();
        ImGui::PushStyleColor(ImGuiCol_Text, colors.mutedForeground);
        ImGui::TextUnformatted("HISTORY");
        ImGui::PopStyleColor();

        ImGui::SameLine(ImGui::GetContentRegionAvail().x - 16.0f);
        ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0, 0, 0, 0));
        ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(colors.accent.x, colors.accent.y,
                                                             colors.accent.z, 0.5f));
        ImGui::PushStyleColor(ImGuiCol_ButtonActive, imshell::Pressed(colors.accent));
        ImGui::PushStyleVar(ImGuiStyleVar_FramePadding,
                            ImVec2(Theme::Spacing::XS, Theme::Spacing::XS));
        if (imshell::IconButton(ICON_FA_TRASH_CAN "##clear_history",
                               imshell::ButtonVariant::Destructive)) {
            history.clear();
        }
        ImGui::PopStyleVar();
        if (ImGui::IsItemHovered()) {
            ImGui::SetTooltip("Clear history");
        }
        ImGui::PopStyleColor(3);
        ImGui::Spacing();

        const ImVec2 historyCursorPos = ImGui::GetCursorScreenPos();
        const bool historyHovered = ImGui::IsMouseHoveringRect(
            historyCursorPos, ImVec2(historyCursorPos.x + ImGui::GetContentRegionAvail().x,
                                     historyCursorPos.y + ImGui::GetContentRegionAvail().y));
        if (!historyHovered) {
            ImGui::PushStyleColor(ImGuiCol_ScrollbarBg, ImVec4(0, 0, 0, 0));
            ImGui::PushStyleColor(ImGuiCol_ScrollbarGrab, ImVec4(0, 0, 0, 0));
            ImGui::PushStyleColor(ImGuiCol_ScrollbarGrabHovered, ImVec4(0, 0, 0, 0));
            ImGui::PushStyleColor(ImGuiCol_ScrollbarGrabActive, ImVec4(0, 0, 0, 0));
        }
        ImGui::BeginChild("HistoryList", ImVec2(0, 0), false, 0);
        renderHistory();
        ImGui::EndChild();
        if (!historyHovered) {
            ImGui::PopStyleColor(4);
        }
    }
    ImGui::EndChild();
}

void DatabaseSidebarNew::renderDatabaseNode(const std::shared_ptr<DatabaseInterface>& db) {
    if (!db) {
        return;
    }

    if (auto* hierarchy = getHierarchy(db)) {
        hierarchy->processPendingDatabaseDrop();
    }

    auto const connectionInfo = db->getConnectionInfo();
    auto const type = connectionInfo.type;
    auto& app = Application::getInstance();
    const auto& colors = app.getCurrentColors();

    const bool isCsv = dearsql::isCsvPath(connectionInfo.path);
    const bool isWorkbook = dearsql::isXlsxPath(connectionInfo.path);
    // a csv or workbook row has no children: double-click opens its tab
    ImGuiTreeNodeFlags dbFlags = ImGuiTreeNodeFlags_OpenOnArrow | ImGuiTreeNodeFlags_FramePadding |
                                 ImGuiTreeNodeFlags_SpanAvailWidth;
    if (!isCsv && !isWorkbook) {
        dbFlags |= ImGuiTreeNodeFlags_OpenOnDoubleClick;
    }
    if (const auto selected = app.getSelectedDatabase(); selected && selected == db) {
        dbFlags |= ImGuiTreeNodeFlags_Selected;
    }

    const bool showSpinner = db->isConnecting();

    auto& texMgr = TextureManager::instance();
    if (!texturesLoaded_) {
        texMgr.loadDatabaseIcons(app.shell());
        texturesLoaded_ = true;
    }

    const std::string dbLabel =
        std::format("   {}###db_{:p}", connectionInfo.name, static_cast<const void*>(db.get()));

    // status colour fills the whole row. Drawn before the node so the label sits
    // on top of it, and kept translucent so the text stays readable against any
    // palette entry in either theme.
    if (auto picked = themes::connectionColor(connectionInfo.color)) {
        ImVec4 accent = *picked;
        const ImVec2 rowMin = ImGui::GetCursorScreenPos();
        const float rowLeft = ImGui::GetWindowPos().x;
        const float rowRight = rowLeft + ImGui::GetWindowContentRegionMax().x;
        accent.w = 0.30f;
        ImGui::GetWindowDrawList()->AddRectFilled(
            ImVec2(rowLeft, rowMin.y), ImVec2(rowRight, rowMin.y + ImGui::GetFrameHeight()),
            ImGui::GetColorU32(accent));
    }

    // a file just opened: open its row, in view, until its tables node opens too
    const bool reveal = app.isRevealing(db.get());
    if (reveal)
        ImGui::SetNextItemOpen(true);
    const bool dbOpen = ImGui::TreeNodeEx(dbLabel.c_str(), dbFlags);
    if (reveal) {
        ImGui::SetScrollHereY();
        // no tables node to wait for: its tab shows the file
        if (isCsv || isWorkbook)
            app.revealDone();
    }
    const ImVec2 nodeMin = ImGui::GetItemRectMin();
    const ImVec2 nodeMax = ImGui::GetItemRectMax();

    // Drag-source: dragging a connection onto a tag group in this sidebar
    // reassigns its env_tag. The payload is the connection id since names are
    // mutable, and the source's own group accepts the drop as a no-op.
    if (ImGui::BeginDragDropSource(ImGuiDragDropFlags_SourceAllowNullID)) {
        const int connId = db->getConnectionId();
        ImGui::SetDragDropPayload("DEARSQL_CONNECTION", &connId, sizeof(int));
        ImGui::TextUnformatted(connectionInfo.name.c_str());
        ImGui::EndDragDropSource();
    }

    const float iconSize = texMgr.getIconSize();
    const auto dbIconPos = ImVec2(nodeMin.x + ImGui::GetTreeNodeToLabelSpacing(),
                                  nodeMin.y + ((nodeMax.y - nodeMin.y) - iconSize) * 0.5f);

    if (showSpinner) {
        const ImVec2 centre(dbIconPos.x + iconSize * 0.5f, dbIconPos.y + iconSize * 0.5f);
        imshell::SpinnerOverlay(ImGui::GetWindowDrawList(), centre, 6.0f, 2,
                               ImGui::GetColorU32(colors.warning));
    } else if (dearsql::isCsvPath(connectionInfo.path)) {
        ImGui::GetWindowDrawList()->AddText(dbIconPos, ImGui::GetColorU32(colors.success),
                                            ICON_FA_FILE_CSV);
    } else if (dearsql::isXlsxPath(connectionInfo.path)) {
        // a workbook opens through sqlite, but isn't one
        ImGui::GetWindowDrawList()->AddText(dbIconPos, ImGui::GetColorU32(colors.success),
                                            ICON_FA_FILE_EXCEL);
    } else {
        ImTextureID iconTex = texMgr.getIcon(type);
        const ImVec2 iconMax = ImVec2(dbIconPos.x + iconSize, dbIconPos.y + iconSize);
        ImGui::GetWindowDrawList()->AddImage(iconTex, dbIconPos, iconMax);
    }

    if (ImGui::IsItemClicked()) {
        app.setSelectedDatabase(db);
    }

    if ((isCsv || isWorkbook) && ImGui::IsItemHovered() &&
        ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left)) {
        auto* file = dynamic_cast<FileDatabase*>(db.get());
        if (isCsv)
            openCsvData(file);
        else
            app.getTabManager()->createWorkbookTab(file);
    }

    ImGui::PushID(db.get());
    handleDatabaseContextMenu(db);
    ImGui::PopID();

    db->checkConnectionStatusAsync();

    auto tryRefresh = [&]<typename T>() {
        if (auto* d = dynamic_cast<T*>(db.get()))
            d->checkRefreshWorkflowAsync();
    };

    switch (type) {
    case DatabaseType::POSTGRESQL:
    case DatabaseType::REDSHIFT:
    case DatabaseType::COCKROACHDB:
        tryRefresh.template operator()<PostgresDatabase>();
        break;
    case DatabaseType::MYSQL:
    case DatabaseType::MARIADB:
    case DatabaseType::TIDB:
        tryRefresh.template operator()<MySQLDatabase>();
        break;
    case DatabaseType::MONGODB:
        tryRefresh.template operator()<MongoDBDatabase>();
        break;
    case DatabaseType::MSSQL:
        tryRefresh.template operator()<MSSQLDatabase>();
        break;
    case DatabaseType::ORACLE:
        tryRefresh.template operator()<OracleDatabase>();
        break;
    case DatabaseType::REDIS:
        tryRefresh.template operator()<RedisDatabase>();
        break;
    case DatabaseType::CASSANDRA:
    case DatabaseType::SCYLLADB:
        tryRefresh.template operator()<CassandraDatabase>();
        break;
    default:
        break;
    }

    if (db->isConnected() && !isFileDatabase(type)) {
        std::vector<std::string> dbNames;

        auto collectNames = [&]<typename T>() {
            if (auto* d = dynamic_cast<T*>(db.get()))
                for (const auto& name : d->getDatabaseDataMap() | std::views::keys)
                    dbNames.push_back(name);
        };

        switch (type) {
        case DatabaseType::POSTGRESQL:
        case DatabaseType::REDSHIFT:
        case DatabaseType::COCKROACHDB:
            collectNames.template operator()<PostgresDatabase>();
            break;
        case DatabaseType::MYSQL:
        case DatabaseType::MARIADB:
        case DatabaseType::TIDB:
            collectNames.template operator()<MySQLDatabase>();
            break;
        case DatabaseType::MSSQL:
            collectNames.template operator()<MSSQLDatabase>();
            break;
        case DatabaseType::ORACLE:
            collectNames.template operator()<OracleDatabase>();
            break;
        case DatabaseType::MONGODB:
            collectNames.template operator()<MongoDBDatabase>();
            break;
        case DatabaseType::REDIS:
            if (auto* redisDb = dynamic_cast<RedisDatabase*>(db.get()))
                for (const auto& info : redisDb->getDatabaseInfoList())
                    dbNames.push_back(std::format("db{}", info.index));
            break;
        case DatabaseType::CASSANDRA:
        case DatabaseType::SCYLLADB:
            collectNames.template operator()<CassandraDatabase>();
            break;
        default:
            break;
        }

        if (!dbNames.empty()) {
            auto* hierarchy = getHierarchy(db);
            const int total = static_cast<int>(dbNames.size());
            int hiddenCount = 0;
            for (const auto& name : dbNames) {
                if (hierarchy && hierarchy->isDatabaseHidden(name))
                    hiddenCount++;
            }
            const int visibleCount = total - hiddenCount;

            const std::string countStr =
                hiddenCount > 0 ? std::format("{}/{}", visibleCount, total) : std::to_string(total);
            const ImVec4& badgeColor = hiddenCount > 0 ? colors.warning : colors.mutedForeground;

            const float textW = ImGui::CalcTextSize(countStr.c_str()).x;
            constexpr float hPad = 4.0f;
            const float btnW = textW + hPad * 2.0f;
            const float rowH = nodeMax.y - nodeMin.y;
            const float rightEdge = ImGui::GetWindowPos().x + ImGui::GetWindowContentRegionMax().x;
            const float btnX = rightEdge - btnW - hPad;

            // draw badge text
            const ImVec2 textPos(btnX + hPad,
                                 nodeMin.y + (rowH - ImGui::GetTextLineHeight()) * 0.5f);
            ImGui::GetWindowDrawList()->AddText(textPos, ImGui::GetColorU32(badgeColor),
                                                countStr.c_str());

            const std::string popupId =
                std::format("##filter_popup_{:p}", static_cast<const void*>(db.get()));
            const ImVec2 badgeMin(btnX, nodeMin.y);
            const ImVec2 badgeMax(btnX + btnW, nodeMax.y);
            const bool badgeHovered = ImGui::IsMouseHoveringRect(badgeMin, badgeMax);

            if (badgeHovered && ImGui::IsMouseClicked(ImGuiMouseButton_Left)) {
                ImGui::OpenPopup(popupId.c_str());
            }

            if (badgeHovered) {
                ImGui::GetWindowDrawList()->AddRectFilled(
                    badgeMin, badgeMax, ImGui::GetColorU32(colors.accent), 3.0f);
                ImGui::GetWindowDrawList()->AddText(textPos, ImGui::GetColorU32(badgeColor),
                                                    countStr.c_str());
            }

            if (imshell::BeginMenuPopup(popupId.c_str())) {
                ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing,
                                    ImVec2(Theme::Spacing::M, Theme::Spacing::M));
                std::sort(dbNames.begin(), dbNames.end());
                for (const auto& name : dbNames) {
                    bool visible = !(hierarchy && hierarchy->isDatabaseHidden(name));
                    if (ImGui::Checkbox(name.c_str(), &visible)) {
                        if (hierarchy)
                            hierarchy->setDatabaseHidden(name, !visible);
                    }
                }
                ImGui::PopStyleVar();
                ImGui::EndPopup();
            }
        }
    }

    if (dbOpen) {
        if (!db->isConnected() && !db->hasAttemptedConnection() && !db->isConnecting()) {
            spdlog::debug("Starting connection to database: {}", connectionInfo.name);
            db->startConnectionAsync();
        }

        if (db->isConnecting()) {
            ImGui::PushStyleColor(ImGuiCol_Text, colors.warning);
            ImGui::Text("  Connecting...");
            ImGui::SameLine(0, Theme::Spacing::S);
            imshell::Spinner("##connecting_spinner", 6.0f, 2, ImGui::GetColorU32(colors.warning));
            ImGui::PopStyleColor();
        } else if (!db->isConnected() && !db->hasAttemptedConnection()) {
            ImGui::PushStyleColor(ImGuiCol_Text, colors.warning);
            ImGui::Text("  Click to connect");
            ImGui::PopStyleColor();
        } else if (db->hasAttemptedConnection() && !db->isConnected() &&
                   !db->getLastConnectionError().empty()) {
            ImGui::PushStyleColor(ImGuiCol_Text, colors.destructive);
            ImGui::TextWrapped("  Connection failed: %s", db->getLastConnectionError().c_str());
            ImGui::PopStyleColor();

            if (connectionInfo.type == DatabaseType::ORACLE &&
                OracleClientInstaller::needsClientInstall()) {
                oracleClientInstaller_.checkStatus();

                if (oracleClientInstaller_.isRunning()) {
                    ImGui::PushStyleColor(ImGuiCol_Text, colors.warning);
                    ImGui::Text("  %s", oracleClientInstaller_.getStatusMessage().c_str());
                    ImGui::SameLine(0, Theme::Spacing::S);
                    imshell::Spinner("##oracle_install_spinner", 6.0f, 2,
                                    ImGui::GetColorU32(colors.warning));
                    ImGui::PopStyleColor();
                } else if (oracleClientInstaller_.getStatus() ==
                           OracleClientInstaller::Status::Done) {
                    OracleClientInstaller::resetContext();
                    db->startConnectionAsync();
                } else {
                    ImGui::Indent(Theme::Spacing::M);
                    if (ImGui::IsItemHovered()) {
                        ImGui::SetTooltip(
                            "Downloads Oracle Instant Client Basic Lite (~30MB) to ~/.dearsql/");
                    }
                    ImGui::Unindent(Theme::Spacing::M);
                }
            }
        } else if (db->isConnected()) {
            if (auto* hierarchy = getHierarchy(db)) {
                hierarchy->renderRootNode();
            }
        }
        if (kAssistant && db->getConnectionInfo().type != DatabaseType::S3)
            renderChatHistoryNode(db);
        ImGui::TreePop();
    }
}

void DatabaseSidebarNew::handleDatabaseContextMenu(const std::shared_ptr<DatabaseInterface>& db) {
    if (!db) {
        return;
    }

    if (imshell::BeginContextMenu(nullptr)) {
        ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing,
                            ImVec2(Theme::Spacing::M, Theme::Spacing::M));

        const auto* hierarchy = getHierarchy(db);
        const bool dumpBusy = hierarchy && hierarchy->hasRunningSqlDump();
        const auto dumpBusyTooltip = [dumpBusy]() {
            if (dumpBusy && ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
                ImGui::SetTooltip("Unavailable while a SQL dump is running on this connection");
            }
        };

        const bool isCsv = dearsql::isCsvPath(db->getConnectionInfo().path);
        const bool isWorkbook = dearsql::isXlsxPath(db->getConnectionInfo().path);
        // csv and workbooks: a document, so a short menu
        const bool isDocument = isCsv || isWorkbook;

        // the editor reads the file itself, connected or not
        if (isCsv && ImGui::MenuItem("Open in CSV Editor")) {
            openCsvData(dynamic_cast<FileDatabase*>(db.get()));
        }
        if (isWorkbook && ImGui::MenuItem("Open Workbook")) {
            Application::getInstance().getTabManager()->createWorkbookTab(
                dynamic_cast<FileDatabase*>(db.get()));
        }

        if (db->isConnected() && isFileDatabase(db->getConnectionInfo().type)) {
            auto* sqliteDb = dynamic_cast<FileDatabase*>(db.get());
            if (sqliteDb) {
                if (ImGui::MenuItem("New SQL Editor")) {
                    Application::getInstance().getTabManager()->createSQLEditorTab("", sqliteDb);
                }
                if (!isDocument && ImGui::MenuItem("Show Diagram")) {
                    Application::getInstance().getTabManager()->createDiagramTab(sqliteDb);
                }
                if (!isDocument)
                    SchemaCompare::renderMenu(sqliteDb);
                if (!isDocument) {
                    ImGui::Separator(); // csv: next section is empty, its separator follows
                }
            }
        }
#ifndef DEARSQL_MOBILE
        if (const auto& path = db->getConnectionInfo().path;
            isFileDatabase(db->getConnectionInfo().type) && !path.empty() &&
            ImGui::MenuItem(kRevealLabel)) {
            revealInFileManager(path);
        }
#endif
        auto& app = Application::getInstance();

        const bool isS3 = db->getConnectionInfo().type == DatabaseType::S3;
        if (isS3) {
            if (ImGui::MenuItem("Create Bucket...", nullptr, false, db->isConnected())) {
                auto s3 = std::dynamic_pointer_cast<S3Database>(db);
                InputDialog::show("Create Bucket", "Bucket name:", "", "Create",
                                  [s3](const std::string& name) -> std::string {
                                      s3->changeBuckets(
                                          [name](const S3Client& c) { c.createBucket(name); });
                                      return "";
                                  });
            }
        } else if (kAssistant && ImGui::MenuItem(ICON_FA_COMMENTS " Open Assistant")) {
            app.getTabManager()->createAIChatTab(db);
            // the agent's tools need the connection open
            if (!db->isConnected() && !db->isConnecting()) {
                db->startConnectionAsync();
            }
        }
        if (!isDocument) {
            ImGui::Separator(); // csv: the edit section is empty, Remove has its own
        }

        if (db->isConnected()) {
            auto dbType = db->getConnectionInfo().type;
            if (dearsql::isPostgresFamily(dbType) || dearsql::isMySQLFamily(dbType) ||
                dbType == DatabaseType::MSSQL) {
                if (ImGui::MenuItem("Create New Database")) {
                    CreateDatabaseDialog::instance().show(&app, db);
                }
                ImGui::Separator();
            }
        }

        // Saving an edit replaces the DatabaseInterface and disconnects the old one,
        // and ~ConnectionPool waits for the session a dump still holds -- freezing
        // the UI thread, Cancel included, until the dump finishes.
        // csv nodes keep the menu minimal: no edit/rename
        if (!isDocument && ImGui::MenuItem("Edit connection", nullptr, false, !dumpBusy)) {
            ConnectionDialog::instance().showEdit(&app, db);
        }
        dumpBusyTooltip();
        if (!isDocument && ImGui::MenuItem("Rename")) {
            const std::string oldName = db->getConnectionInfo().name;
            InputDialog::show(
                "Rename Connection", "New name:", oldName, "Rename",
                [db, &app, oldName](const std::string& newName) -> std::string {
                    if (app.getAppState()->renameConnection(db->getConnectionId(), newName)) {
                        auto info = db->getConnectionInfo();
                        info.name = newName;
                        db->setConnectionInfo(info);
                        return "";
                    }
                    return "Failed to rename connection";
                },
                nullptr,
                [oldName](const std::string& newName) -> std::string {
                    if (newName == oldName)
                        return "New name must be different";
                    if (newName.empty())
                        return "Name cannot be empty";
                    return "";
                });
        }

        if (db->isConnected() && !isFileDatabase(db->getConnectionInfo().type)) {
            if (ImGui::MenuItem("Disconnect", nullptr, false, !dumpBusy)) {
                db->disconnect();
            }
            dumpBusyTooltip();
        }

        ImGui::Separator();
        if (ImGui::MenuItem(isDocument ? "Remove" : "Remove Database", nullptr, false, !dumpBusy)) {
            auto const connectionInfo = db->getConnectionInfo();
            Alert::show(
                "Remove Database",
                std::format("Remove '{}' and delete the saved connection?", connectionInfo.name),
                {{"Cancel", []() {}, AlertButton::Style::Cancel},
                 {"Remove",
                  [db, connectionInfo]() {
                      auto& app = Application::getInstance();
                      if (app.getAppState()->deleteConnection(db->getConnectionId())) {
                          spdlog::debug("Removed saved connection: {}", connectionInfo.name);
                      }
                      spdlog::debug("Database removed: {}", connectionInfo.name);
                      app.removeDatabase(db);
                  },
                  AlertButton::Style::Destructive}});
        }
        dumpBusyTooltip();
        ImGui::Separator();
        if (ImGui::MenuItem("Refresh", nullptr, false, !dumpBusy)) {
            spdlog::debug("Refreshing connection for database: {}", db->getConnectionInfo().name);
            db->refreshConnection();
        }
        dumpBusyTooltip();
        ImGui::PopStyleVar();
        ImGui::EndPopup();
    }
}

void DatabaseSidebarNew::renderChatHistoryNode(const std::shared_ptr<DatabaseInterface>& db) {
    auto& app = Application::getInstance();
    const auto& colors = app.getCurrentColors();
    const std::string label =
        std::format("   Chat History###chat_history_{:p}", static_cast<const void*>(db.get()));
    const bool open = ImGui::TreeNodeEx(label.c_str(), ImGuiTreeNodeFlags_FramePadding |
                                                           ImGuiTreeNodeFlags_SpanAvailWidth);
    const ImVec2 min = ImGui::GetItemRectMin();
    ImGui::GetWindowDrawList()->AddText(
        ImVec2(min.x + ImGui::GetTreeNodeToLabelSpacing(),
               min.y + (ImGui::GetItemRectSize().y - ImGui::GetTextLineHeight()) * 0.5f),
        ImGui::GetColorU32(colors.hues.purple), ICON_FA_COMMENTS);
    const auto newChat = [&] {
        app.getTabManager()->createAIChatTab(db);
        if (!db->isConnected() && !db->isConnecting()) {
            db->startConnectionAsync(); // the agent's tools need the connection open
        }
    };
    // New on the header's menu too, so it works with no chats yet
    if (imshell::BeginContextMenu()) {
        ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing,
                            ImVec2(Theme::Spacing::M, Theme::Spacing::M));
        if (ImGui::MenuItem("New")) {
            newChat();
        }
        ImGui::PopStyleVar();
        ImGui::EndPopup();
    }
    if (!open) {
        return;
    }

    // ponytail: re-reads sqlite every 2s while open to catch turns saved by chat tabs
    auto& cache = chatHistory_[db->getConnectionId()];
    if (cache.fetchedAt < 0.0 || ImGui::GetTime() - cache.fetchedAt > 2.0) {
        cache.sessions = app.getAppState()->getAiSessions(db->getConnectionId());
        cache.fetchedAt = ImGui::GetTime();
    }

    if (cache.sessions.empty()) {
        ImGui::TextColored(colors.mutedForeground, "  No chats yet");
    }
    constexpr ImGuiTreeNodeFlags leafFlags = ImGuiTreeNodeFlags_Leaf |
                                             ImGuiTreeNodeFlags_NoTreePushOnOpen |
                                             ImGuiTreeNodeFlags_FramePadding |
                                             // the label is drawn by hand, so the row needs
                                             // its full width to stay clickable
                                             ImGuiTreeNodeFlags_SpanAvailWidth;
    int deleteId = 0;
    for (const auto& session : cache.sessions) {
        // label drawn by hand: the title is clipped with an ellipsis to leave room for the age
        const std::string itemLabel = std::format("###chat_{}", session.id);
        ImGui::TreeNodeEx(itemLabel.c_str(), leafFlags);
        const ImVec2 itemMin = ImGui::GetItemRectMin();
        const float textY =
            itemMin.y + (ImGui::GetItemRectSize().y - ImGui::GetTextLineHeight()) * 0.5f;
        const float iconX = itemMin.x + ImGui::GetTreeNodeToLabelSpacing();
        ImDrawList* drawList = ImGui::GetWindowDrawList();
        drawList->AddText(ImVec2(iconX, textY), ImGui::GetColorU32(colors.mutedForeground),
                          ICON_FA_COMMENT);

        // dim age anchored to the right edge, like the table size badge
        const std::string age = relativeAge(session.updatedAt);
        const float rightEdge = ImGui::GetWindowPos().x + ImGui::GetWindowContentRegionMax().x;
        const float ageX = rightEdge - ImGui::CalcTextSize(age.c_str()).x - Theme::Spacing::M;
        drawList->AddText(ImVec2(ageX, textY), ImGui::GetColorU32(colors.mutedForeground), age.c_str());

        const float titleX = iconX + ImGui::CalcTextSize(ICON_FA_COMMENT).x + Theme::Spacing::S;
        const float titleMaxX = ageX - Theme::Spacing::S;
        if (titleMaxX > titleX) {
            ImGui::PushStyleColor(ImGuiCol_Text, colors.foreground);
            ImGui::RenderTextEllipsis(drawList, ImVec2(titleX, textY),
                                      ImVec2(titleMaxX, textY + ImGui::GetTextLineHeight()),
                                      titleMaxX, session.title.c_str(), nullptr, nullptr);
            ImGui::PopStyleColor();
        }

        if (ImGui::IsItemClicked()) {
            app.getTabManager()->createAIChatTab(db, &session);
        }
        if (ImGui::IsItemHovered()) {
            ImGui::SetTooltip("%s", session.title.c_str());
        }
        if (imshell::BeginContextMenu()) {
            ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing,
                                ImVec2(Theme::Spacing::M, Theme::Spacing::M));
            if (ImGui::MenuItem("New")) {
                newChat();
            }
            if (ImGui::MenuItem("Open")) {
                app.getTabManager()->createAIChatTab(db, &session);
            }
            if (ImGui::MenuItem("Delete")) {
                deleteId = session.id;
            }
            ImGui::PopStyleVar();
            ImGui::EndPopup();
        }
    }
    if (deleteId > 0) {
        app.getAppState()->deleteAiSession(deleteId);
        app.getTabManager()->forgetChatSession(deleteId);
        cache.fetchedAt = -1.0;
    }
    ImGui::TreePop();
}
