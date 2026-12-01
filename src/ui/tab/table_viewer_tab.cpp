#include "ui/tab/table_viewer_tab.hpp"
#include "ui/tab/session_node.hpp"
#include <nlohmann/json.hpp>
#include "IconsFontAwesome6.h"
#include "application.hpp"
#include "database/connection_pool.hpp"
#include "database/database_node.hpp"
#include "database/ddl_utils.hpp"
#include "database/read_only.hpp"
#include "database/sql_builder.hpp"
#include "imgui.h"
#include "imshell/button.hpp"
#include "imshell/menu.hpp"
#include "imshell/spinner.hpp"
#include "themes.hpp"
#include "ui/query_history.hpp"
#include <algorithm>
#include <cctype>
#include <cstring>
#include <format>
#include <functional>
#include <iostream>
#include <spdlog/spdlog.h>
#include <string_view>
#include <utility>

namespace {

    bool isNumericColumnType(const std::string& type) {
        std::string lower;
        lower.reserve(type.size());
        for (char c : type)
            lower += static_cast<char>(std::tolower(static_cast<unsigned char>(c)));

        // strip parameterized suffix like "decimal(10,2)"
        if (const auto paren = lower.find('('); paren != std::string::npos)
            lower.resize(paren);
        while (!lower.empty() && std::isspace(static_cast<unsigned char>(lower.back())))
            lower.pop_back();

        static constexpr std::string_view numeric[] = {
            "int",     "integer",    "smallint",    "bigint",
            "tinyint", "mediumint",  "varint",      "int2",
            "int4",    "int8",       "numeric",     "decimal",
            "real",    "float",      "double",      "double precision",
            "money",   "smallmoney", "counter",     "number",
            "serial",  "bigserial",  "smallserial",
        };
        for (auto t : numeric) {
            if (lower == t)
                return true;
        }
        return false;
    }

    std::string formatSqlLiteral(const Column& col, const std::string& val) {
        if (isNullSentinel(val))
            return "NULL";
        if (isBoolSentinel(val))
            return boolSentinelValue(val) ? "TRUE" : "FALSE";
        if (isNumericColumnType(col.type))
            return val;
        return "'" + ddl_utils::escapeSingleQuotes(val) + "'";
    }

} // namespace

TableViewerTab::TableViewerTab(const std::string& name, std::string databasePath, Table table,
                               IDatabaseNode* node)
    : Tab(name, TabType::TABLE_VIEWER), databasePath(std::move(databasePath)),
      table_(std::move(table)), node_(node) {
    initializeTableRenderer();
    initializeFilterAutoComplete();
    loadDataAsync();
}

TableViewerTab::~TableViewerTab() {
    // a slow view must not freeze the ui on close: cancel it server-side so the
    // pooled connection comes back, then let the worker unwind on its own. the
    // tasks keep the connection alive and stop between calls once detached
    if (dataLoadOp.isRunning()) {
        ConnectionPoolBase::cancelQueriesOn(dataLoadOp.workerId());
    }
    dataLoadOp.detach();
    if (sqlExecutionOp.isRunning()) {
        ConnectionPoolBase::cancelQueriesOn(sqlExecutionOp.workerId());
    }
    sqlExecutionOp.detach();
    if (ddlOp_.isRunning()) {
        ConnectionPoolBase::cancelQueriesOn(ddlOp_.workerId());
    }
    ddlOp_.detach();
    if (profileOp_.isRunning()) {
        ConnectionPoolBase::cancelQueriesOn(profileOp_.workerId());
    }
    profileOp_.detach();
}

void TableViewerTab::render() {
    const auto& colors = Application::getInstance().getCurrentColors();

    ImGui::PushStyleColor(ImGuiCol_Button, colors.muted);
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, colors.accent);
    ImGui::PushStyleColor(ImGuiCol_ButtonActive, imshell::Pressed(colors.accent));

    checkAsyncLoadStatus();

    // Cmd/Ctrl+S to save — only when no cell input is active
    if (hasChanges && !tableRenderer->isEditing() &&
        ImGui::IsWindowFocused(ImGuiFocusedFlags_RootAndChildWindows) &&
        (ImGui::GetIO().KeyMods & ImGuiMod_Shortcut) && ImGui::IsKeyPressed(ImGuiKey_S, false)) {
        saveChanges();
    }

    // narrow: buttons in a menu
    const float barWidth = ImGui::GetContentRegionAvail().x;
    const bool narrowBar = barWidth < 640.0f;

    // Filter input with auto-completion
    if (filterAutoComplete) {
        filterAutoComplete->setWidth(
            narrowBar ? barWidth - ImGui::GetFrameHeight() - Theme::Spacing::M * 2 : 400.0f);
        if (filterAutoComplete->render("##filter", filterBuffer, sizeof(filterBuffer)))
            applyFilter();
    }

    const std::vector<int> selectedRows = tableRenderer->getSelectedRows();
    const bool hasRowSelected = !selectedRows.empty() && !readOnlyConnection_;

    if (narrowBar) {
        ImGui::SameLine(0, Theme::Spacing::M);
        ImGui::PushStyleColor(ImGuiCol_Text, hasChanges ? colors.warning : colors.foreground);
        if (imshell::IconButton(ICON_FA_ELLIPSIS))
            ImGui::OpenPopup("##table_actions");
        ImGui::PopStyleColor();
        if (imshell::BeginMenuPopup("##table_actions")) {
            ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing,
                                ImVec2(Theme::Spacing::M, Theme::Spacing::M));
            if (ImGui::MenuItem(ICON_FA_ARROWS_ROTATE "  Refresh"))
                refreshData();
            ImGui::Separator();
            if (ImGui::MenuItem(ICON_FA_FLOPPY_DISK "  Save Changes", nullptr, false, hasChanges))
                saveChanges();
            if (ImGui::MenuItem(ICON_FA_XMARK "  Reject Changes", nullptr, false, hasChanges))
                cancelChanges();
            ImGui::Separator();
            if (ImGui::MenuItem(ICON_FA_PLUS "  Add Row", nullptr, false, !readOnlyConnection_))
                addRow();
            if (ImGui::MenuItem(ICON_FA_CLONE "  Duplicate Row", nullptr, false, hasRowSelected))
                duplicateRow(selectedRow);
            if (ImGui::MenuItem(ICON_FA_TRASH_CAN "  Delete Selected Rows", nullptr, false,
                                hasRowSelected))
                deleteRows(selectedRows);
            ImGui::PopStyleVar();
            ImGui::EndPopup();
        }
    } else {
        // Refresh, Save, Reject buttons next to filter
        ImGui::SameLine(0, Theme::Spacing::M);
        ImGui::PushStyleColor(ImGuiCol_Text, colors.primary);
        if (imshell::IconButton(ICON_FA_ARROWS_ROTATE)) {
            refreshData();
        }
        ImGui::PopStyleColor();
        if (ImGui::IsItemHovered()) {
            ImGui::SetTooltip("Refresh");
        }

        ImGui::SameLine();
        if (hasChanges) {
            ImGui::PushStyleColor(ImGuiCol_Text, colors.success);
            if (imshell::IconButton(ICON_FA_FLOPPY_DISK, imshell::ButtonVariant::Primary)) {
                saveChanges();
            }
            ImGui::PopStyleColor();
        } else {
            ImGui::BeginDisabled();
            imshell::IconButton(ICON_FA_FLOPPY_DISK, imshell::ButtonVariant::Primary);
            ImGui::EndDisabled();
        }
        if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
            ImGui::SetTooltip("Save");
        }

        ImGui::SameLine();
        if (hasChanges) {
            ImGui::PushStyleColor(ImGuiCol_Text, colors.destructive);
            if (imshell::IconButton(ICON_FA_XMARK, imshell::ButtonVariant::Destructive)) {
                cancelChanges();
            }
            ImGui::PopStyleColor();
        } else {
            ImGui::BeginDisabled();
            imshell::IconButton(ICON_FA_XMARK, imshell::ButtonVariant::Destructive);
            ImGui::EndDisabled();
        }
        if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
            ImGui::SetTooltip("Reject changes");
        }

        ImGui::SameLine();
        if (readOnlyConnection_)
            ImGui::BeginDisabled();
        if (imshell::IconButton(ICON_FA_PLUS)) {
            addRow();
        }
        if (readOnlyConnection_)
            ImGui::EndDisabled();
        if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
            ImGui::SetTooltip(readOnlyConnection_ ? "Connection is read-only" : "Add row");
        }

        ImGui::SameLine();
        if (!hasRowSelected)
            ImGui::BeginDisabled();
        ImGui::PushStyleColor(ImGuiCol_Text, colors.primary);
        if (imshell::IconButton(ICON_FA_CLONE)) {
            duplicateRow(selectedRow);
        }
        ImGui::PopStyleColor();
        if (!hasRowSelected)
            ImGui::EndDisabled();
        if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
            ImGui::SetTooltip("Duplicate row");
        }

        ImGui::SameLine();
        if (!hasRowSelected)
            ImGui::BeginDisabled();
        ImGui::PushStyleColor(ImGuiCol_Text, colors.destructive);
        if (imshell::IconButton(ICON_FA_TRASH_CAN, imshell::ButtonVariant::Destructive)) {
            deleteRows(selectedRows);
        }
        ImGui::PopStyleColor();
        if (!hasRowSelected)
            ImGui::EndDisabled();
        if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
            ImGui::SetTooltip("Delete selected rows");
        }

        if (hasChanges) {
            ImGui::SameLine(0, Theme::Spacing::L);
            ImGui::TextColored(colors.warning, "Unsaved changes");
        }

        if (readOnlyConnection_) {
            ImGui::SameLine(0, Theme::Spacing::L);
            ImGui::TextColored(colors.mutedForeground, ICON_FA_LOCK " Read-only");
        }
    }

    ImGui::Dummy(ImVec2(0, Theme::Spacing::M));

    // Show loading error if any
    if (hasLoadingError) {
        ImGui::PushStyleColor(ImGuiCol_Text, colors.destructive);
        ImGui::TextWrapped("Error loading data: %s", loadingError.c_str());
        ImGui::PopStyleColor();

        ImGui::SameLine();
        if (imshell::SmallButton("Copy")) {
            const std::string errorText = "Error loading data: " + loadingError;
            ImGui::SetClipboardText(errorText.c_str());
        }
    }

    // Reserve space for bottom controls (pagination + action buttons)
    const float bottomControlsHeight = themes::bottomBarHeight();
    const float availableHeight = ImGui::GetContentRegionAvail().y - bottomControlsHeight;

    // Horizontal layout: table area | panel content (when open) | toggle strip (always)
    constexpr float toggleStripWidth = 28.0f;
    const float panelContentWidth = rightPanelOpen ? rightPanelWidth : 0.0f;
    const float totalAvailableWidth = ImGui::GetContentRegionAvail().x;
    float tableAreaWidth = totalAvailableWidth - toggleStripWidth - panelContentWidth;
    tableAreaWidth = std::max(200.0f, tableAreaWidth);

    // Table display in a child window to prevent cutoff
    if (ImGui::BeginChild("TableArea", ImVec2(tableAreaWidth, availableHeight),
                          ImGuiChildFlags_None)) {
        if (dataLoadOp.isRunning()) {
            ImGui::Text("Loading table data...");
        } else if (!table_.columns.empty() && !tableData.empty()) {
            if (dataView_ == 1 || dataView_ == 2) {
                std::vector<std::string> names;
                for (const auto& c : table_.columns)
                    names.push_back(c.name);
                if (dataView_ == 1)
                    jsonView_.render("##table_json", names, tableData);
                else
                    chart_.render("##table_chart", names, tableData);
            } else {
                // Update table renderer with current data
                tableRenderer->setColumns(table_.columns);
                tableRenderer->setData(tableData);
                tableRenderer->setCellEditedStatus(editedCells);
                tableRenderer->setRowsPendingDelete(rowsPendingDelete);
                tableRenderer->setSelectedCell(selectedRow, selectedCol);
                tableRenderer->setRowNumberOffset(currentPage * rowsPerPage);
                tableRenderer->setSortColumn(sortColumn, sortDirection);

                tableRenderer->render("TableData");
            }
        } else {
            if (hasLoadingError) {
                // the message itself is in the banner above
                ImGui::TextColored(colors.destructive, "Error loading data");
            } else if (!currentFilter.empty()) {
                ImGui::Text("No rows match the filter: %s", currentFilter.c_str());
                ImGui::TextColored(
                    ImVec4(0.6f, 0.6f, 0.6f, 1.0f),
                    "Try a different filter condition or click 'Clear Filter' to see all data.");
            } else {
                ImGui::Text("No data to display. Execute a query to see results here.");
            }
        }
    }
    ImGui::EndChild();

    // Panel content (when open)
    if (rightPanelOpen) {
        ImGui::SameLine(0, 0);
        renderRightPanel(panelContentWidth, availableHeight);
    }

    // Toggle strip on the far right (always visible)
    ImGui::SameLine(0, 0);
    renderRightPanelToggleStrip(toggleStripWidth, availableHeight);

    // Pagination controls at the bottom
    ImGui::Dummy(ImVec2(0, Theme::Spacing::XS));

    // narrow: no first/last or page size
    const bool narrow = ImGui::GetContentRegionAvail().x < 560.0f;

    // data / json on the left, paging on the right (width from last frame)
    if (imshell::SegmentedTabs("##data_view", {"Data", "JSON", "Chart"}, &dataView_)) {
        jsonView_.invalidate(); // edits since the last look
        chart_.invalidate();
    }
    if (dataLoadOp.isRunning()) {
        ImGui::SameLine(0, Theme::Spacing::M);
        ImGui::AlignTextToFramePadding();
        ImGui::Text("Loading...");
    }
    ImGui::SameLine();
    const float lineEnd = ImGui::GetCursorPosX() + ImGui::GetContentRegionAvail().x -
                          Application::getInstance().fpsCounterWidth();
    ImGui::SetCursorPosX(std::max(ImGui::GetCursorPosX(), lineEnd - paginationWidth_));
    const float paginationStart = ImGui::GetCursorScreenPos().x;

    // an empty result is still one (empty) page, not "1 of 0"
    const int totalPages = std::max(1, (totalRows + rowsPerPage - 1) / rowsPerPage);

    ImGui::PushStyleColor(ImGuiCol_Text, colors.primary);
    if (!narrow) {
        if (imshell::IconButton("<<") && currentPage > 0) {
            firstPage();
        }
        ImGui::SameLine();
    }

    if (imshell::IconButton("<") && currentPage > 0) {
        previousPage();
    }
    ImGui::PopStyleColor();
    ImGui::SameLine(0, Theme::Spacing::M);

    if (narrow)
        ImGui::Text("%d / %d", currentPage + 1, totalPages);
    else
        ImGui::Text("Page %d of %d (%d rows)", currentPage + 1, totalPages, totalRows);
    ImGui::SameLine(0, Theme::Spacing::M);

    ImGui::PushStyleColor(ImGuiCol_Text, colors.primary);
    if (imshell::IconButton(">") && currentPage < totalPages - 1) {
        nextPage();
    }
    if (!narrow) {
        ImGui::SameLine();
        if (imshell::IconButton(">>") && currentPage < totalPages - 1) {
            lastPage();
        }
    }
    ImGui::PopStyleColor();

    // Page size selector
    if (!narrow) {
        ImGui::SameLine(0, Theme::Spacing::L);
        ImGui::SetNextItemWidth(80.0f);

        static const int pageSizeOptions[] = {10, 25, 50, 100, 200, 500};
        static const char* pageSizeLabels[] = {"10", "25", "50", "100", "200", "500"};
        int currentSizeIndex = -1;

        // Find current size in options
        for (int i = 0; i < IM_ARRAYSIZE(pageSizeOptions); i++) {
            if (pageSizeOptions[i] == rowsPerPage) {
                currentSizeIndex = i;
                break;
            }
        }

        // Store the string to avoid dangling pointer
        std::string customSizeLabel;
        const char* currentSizeLabel;
        if (currentSizeIndex >= 0) {
            currentSizeLabel = pageSizeLabels[currentSizeIndex];
        } else {
            customSizeLabel = std::to_string(rowsPerPage);
            currentSizeLabel = customSizeLabel.c_str();
        }

        if (imshell::BeginSelect("##pagesize", currentSizeLabel)) {
            for (int i = 0; i < IM_ARRAYSIZE(pageSizeOptions); i++) {
                const bool isSelected = (pageSizeOptions[i] == rowsPerPage);
                if (ImGui::Selectable(pageSizeLabels[i], isSelected)) {
                    if (pageSizeOptions[i] != rowsPerPage) {
                        // Calculate first row index with old page size
                        const int oldRowsPerPage = rowsPerPage;
                        const int firstRowOnCurrentPage = currentPage * oldRowsPerPage;

                        // Update to new page size
                        rowsPerPage = pageSizeOptions[i];

                        // Calculate new page to stay on approximately the same data
                        currentPage = firstRowOnCurrentPage / rowsPerPage;

                        // Reload data with new page size
                        loadDataAsync();
                    }
                }
                if (isSelected) {
                    ImGui::SetItemDefaultFocus();
                }
            }
            imshell::EndSelect();
        }
        if (ImGui::IsItemHovered()) {
            ImGui::SetTooltip("Rows per page");
        }
    }
    ImGui::SameLine(0, 0);
    paginationWidth_ = ImGui::GetCursorScreenPos().x - paginationStart;
    ImGui::NewLine();

    // Check async SQL execution status
    checkSQLExecutionStatus();

    // Show save confirmation dialog if needed
    showSaveConfirmationDialog();

    ImGui::PopStyleColor(3);
}

void TableViewerTab::nextPage() {
    const int totalPages = (totalRows + rowsPerPage - 1) / rowsPerPage;
    if (currentPage < totalPages - 1 && !dataLoadOp.isRunning()) {
        currentPage++;
        // When moving to next page from keyboard navigation, select first row
        if (selectedRow >= 0 && selectedCol >= 0) {
            selectedRow = 0; // Select first row of new page
        }
        loadDataAsync();
    }
}

void TableViewerTab::previousPage() {
    if (currentPage > 0 && !dataLoadOp.isRunning()) {
        currentPage--;
        // When moving to previous page from keyboard navigation, select last row
        if (selectedRow >= 0 && selectedCol >= 0) {
            // We'll set this to the last row after data loads
            selectedRow =
                rowsPerPage - 1; // This will be adjusted in checkAsyncLoadStatus if needed
        }
        loadDataAsync();
    }
}

void TableViewerTab::firstPage() {
    if (!dataLoadOp.isRunning()) {
        currentPage = 0;
        loadDataAsync();
    }
}

void TableViewerTab::lastPage() {
    if (dataLoadOp.isRunning())
        return;

    const int totalPages = (totalRows + rowsPerPage - 1) / rowsPerPage;
    currentPage = std::max(0, totalPages - 1);
    loadDataAsync();
}

void TableViewerTab::refreshData() {
    if (!dataLoadOp.isRunning()) {
        countedFilter_.reset();
        // Reset selection state
        selectedRow = -1;
        selectedCol = -1;
        hasChanges = false;
        rowsPendingDelete.clear();
        hasLoadingError = false;
        loadingError.clear();

        // Clear edited cells tracking
        for (auto& row : editedCells) {
            std::fill(row.begin(), row.end(), false);
        }

        loadDataAsync();
    }
}

void TableViewerTab::saveChanges() {
    if (!hasChanges) {
        return;
    }

    // Generate SQL statements for the changes
    pendingUpdateSQL = generateUpdateSQL();

    if (pendingUpdateSQL.empty()) {
        // No valid SQL generated, just clear changes
        hasChanges = false;
        rowsPendingDelete.assign(tableData.size(), false);
        originalData = tableData;
        isNewRow.assign(tableData.size(), false);
        for (auto& row : editedCells) {
            std::fill(row.begin(), row.end(), false);
        }
        return;
    }

    // Show confirmation dialog
    showSaveDialog = true;
}

void TableViewerTab::cancelChanges() {
    // Remove newly added rows (iterate backwards to preserve indices)
    for (int i = static_cast<int>(isNewRow.size()) - 1; i >= 0; i--) {
        if (isNewRow[i]) {
            tableData.erase(tableData.begin() + i);
            originalData.erase(originalData.begin() + i);
            editedCells.erase(editedCells.begin() + i);
            isNewRow.erase(isNewRow.begin() + i);
            rowsPendingDelete.erase(rowsPendingDelete.begin() + i);
        }
    }

    // Restore original data for remaining rows
    tableData = originalData;
    rowsPendingDelete.assign(tableData.size(), false);
    hasChanges = false;

    // Clear edited cells tracking
    for (auto& row : editedCells) {
        std::fill(row.begin(), row.end(), false);
    }

    // Reset selection state
    selectedRow = -1;
    selectedCol = -1;
}

void TableViewerTab::deleteRows(const std::vector<int>& rows) {
    std::vector<int> sortedRows = rows;
    std::ranges::sort(sortedRows, std::greater{});
    const auto uniqueEnd = std::ranges::unique(sortedRows).begin();
    sortedRows.erase(uniqueEnd, sortedRows.end());

    int nextSelectedRow = -1;
    for (const int row : sortedRows) {
        if (row < 0 || row >= static_cast<int>(tableData.size())) {
            continue;
        }
        nextSelectedRow = row;

        if (row < static_cast<int>(isNewRow.size()) && isNewRow[row]) {
            tableData.erase(tableData.begin() + row);
            originalData.erase(originalData.begin() + row);
            editedCells.erase(editedCells.begin() + row);
            isNewRow.erase(isNewRow.begin() + row);
            rowsPendingDelete.erase(rowsPendingDelete.begin() + row);
        } else {
            if (rowsPendingDelete.size() != tableData.size()) {
                rowsPendingDelete.resize(tableData.size(), false);
            }
            rowsPendingDelete[row] = true;
        }
    }

    if (nextSelectedRow < 0) {
        return;
    }
    if (tableData.empty()) {
        selectedRow = -1;
        selectedCol = -1;
    } else {
        selectedRow = std::min(nextSelectedRow, static_cast<int>(tableData.size()) - 1);
        selectedCol = table_.columns.empty()
                          ? -1
                          : std::clamp(selectedCol, 0, static_cast<int>(table_.columns.size()) - 1);
    }
    hasChanges = hasPendingChanges();
}

void TableViewerTab::duplicateRow(int row) {
    if (row < 0 || row >= static_cast<int>(tableData.size()) || table_.columns.empty())
        return;

    const int insertIdx = row + 1;
    std::vector<std::string> newRow = tableData[row];

    tableData.insert(tableData.begin() + insertIdx, newRow);
    originalData.insert(originalData.begin() + insertIdx,
                        std::vector<std::string>(table_.columns.size(), ""));
    editedCells.insert(editedCells.begin() + insertIdx,
                       std::vector<bool>(table_.columns.size(), true));
    isNewRow.insert(isNewRow.begin() + insertIdx, true);
    rowsPendingDelete.insert(rowsPendingDelete.begin() + insertIdx, false);

    hasChanges = true;
    selectedRow = insertIdx;
    selectedCol = 0;
}

void TableViewerTab::addRow() {
    if (table_.columns.empty())
        return;

    // Insert below selected row, or at end
    int insertIdx = (selectedRow >= 0) ? selectedRow + 1 : static_cast<int>(tableData.size());

    // Create empty row
    std::vector<std::string> newRow(table_.columns.size(), "");

    tableData.insert(tableData.begin() + insertIdx, newRow);
    originalData.insert(originalData.begin() + insertIdx,
                        std::vector<std::string>(table_.columns.size(), ""));
    editedCells.insert(editedCells.begin() + insertIdx,
                       std::vector<bool>(table_.columns.size(), true));
    isNewRow.insert(isNewRow.begin() + insertIdx, true);
    rowsPendingDelete.insert(rowsPendingDelete.begin() + insertIdx, false);

    hasChanges = true;

    // Select first cell of new row
    selectedRow = insertIdx;
    selectedCol = 0;
}

void TableViewerTab::selectCell(const int row, const int col) {
    const int tableSize = static_cast<int>(tableData.size());
    const int totalCols = static_cast<int>(table_.columns.size());
    if (row >= 0 && row < tableSize && col >= 0 && col < totalCols) {
        selectedRow = row;
        selectedCol = col;
    }
}

void TableViewerTab::loadDataAsync() {
    touchSession(); // filter, sort or page: what a restore shows
    // a sort or page-size change while a page loads: run once more after it with
    // the latest state, instead of start() silently refusing it
    if (dataLoadOp.isRunning()) {
        reloadQueued_ = true;
        return;
    }
    hasLoadingError = false;
    loadingError.clear();

    // Clear current data to show loading state if filter changed
    if (filterChanged) {
        tableData.clear();
        totalRows = 0;
        countedFilter_.reset(); // the count it keyed was just cleared
        filterChanged = false;
        spdlog::debug("Cleared previous filtered data, starting fresh load");
    }

    // Build ORDER BY clause from sort state
    std::string orderByClause;
    if (sortColumn >= 0 && sortDirection != SortDirection::None && !sortColumnName.empty()) {
        const auto builder = createSQLBuilder(node_->getDatabaseType());
        orderByClause = std::format("{} {}", builder->quoteIdentifier(sortColumnName),
                                    sortDirection == SortDirection::Ascending ? "ASC" : "DESC");
    }

    // everything the worker needs is copied; it must not touch `this`
    dataLoadOp.startCancellable([node = node_, keep = keepOwnerAlive(node_), table = table_,
                                 filter = currentFilter, orderByClause, limit = rowsPerPage,
                                 offset = currentPage * rowsPerPage,
                                 count = countedFilter_ != currentFilter](std::stop_token stop) {
        LoadResult result;
        result.filter = filter;
        try {
            if (count)
                result.totalRows = node->getRowCount(table, filter);
            // closed meanwhile: a retired node may be gone after the first call
            if (stop.stop_requested())
                return result;
            result.rows = node->getTableData(table, limit, offset, filter, orderByClause);
        } catch (const std::exception& e) {
            result.error = e.what();
        }
        return result;
    });
}

void TableViewerTab::checkAsyncLoadStatus() {
    dataLoadOp.check([this](LoadResult result) {
        if (!result.error.empty()) {
            hasLoadingError = true;
            loadingError = std::move(result.error);
        } else {
            // an open edit belongs to the rows being replaced
            if (tableRenderer)
                tableRenderer->exitEditMode(false);
            if (result.totalRows >= 0) {
                totalRows = result.totalRows;
                countedFilter_ = std::move(result.filter);
            }
            tableData = std::move(result.rows);
            originalData = tableData;
            hasChanges = false;
            editedCells = std::vector<std::vector<bool>>(
                tableData.size(), std::vector<bool>(table_.columns.size(), false));
            isNewRow = std::vector<bool>(tableData.size(), false);
            rowsPendingDelete = std::vector<bool>(tableData.size(), false);
        }

        // Auto-select first cell on initial load
        if (!initialSelectionDone && !tableData.empty() && !table_.columns.empty()) {
            selectedRow = 0;
            selectedCol = 0;
            initialSelectionDone = true;
        }

        // update filter autocomplete with column names
        if (!table_.columns.empty() && filterAutoComplete) {
            std::vector<std::string> colNames;
            colNames.reserve(table_.columns.size());
            for (const auto& c : table_.columns)
                colNames.push_back(c.name);
            filterAutoComplete->addKeywords(colNames);
        }

        // Add to query history if load was successful
        if (!hasLoadingError && !tableData.empty()) {
            const auto builder = createSQLBuilder(node_->getDatabaseType());
            const int offset = currentPage * rowsPerPage;
            std::string query =
                std::format("SELECT * FROM {}", builder->quoteIdentifier(table_.name));
            if (!currentFilter.empty()) {
                query += std::format(" WHERE {}", currentFilter);
            }
            if (sortColumn >= 0 && sortDirection != SortDirection::None &&
                !sortColumnName.empty()) {
                query += std::format(" ORDER BY {} {}", builder->quoteIdentifier(sortColumnName),
                                     sortDirection == SortDirection::Ascending ? "ASC" : "DESC");
            }
            query += std::format(" LIMIT {} OFFSET {}", rowsPerPage, offset);

            QueryHistory::instance().add(query, static_cast<int>(tableData.size()));
        }
    });
    // the page that just landed was asked for before the latest change
    if (reloadQueued_ && !dataLoadOp.isRunning()) {
        reloadQueued_ = false;
        loadDataAsync();
    }
}

std::vector<std::string> TableViewerTab::getPrimaryKeyColumns() const {
    std::vector<std::string> pkColumns;
    for (const auto& column : table_.columns) {
        if (column.isPrimaryKey) {
            pkColumns.push_back(column.name);
        }
    }
    return pkColumns;
}

std::string TableViewerTab::buildTableRef() const {
    const auto builder = createSQLBuilder(node_->getDatabaseType());
    if (const auto dotPos = table_.name.find('.'); dotPos != std::string::npos) {
        const std::string schemaName = table_.name.substr(0, dotPos);
        const std::string tableNameOnly = table_.name.substr(dotPos + 1);
        return std::format("{}.{}", builder->quoteIdentifier(schemaName),
                           builder->quoteIdentifier(tableNameOnly));
    }
    return builder->quoteIdentifier(table_.name);
}

std::string TableViewerTab::buildRowWhere(const std::vector<std::string>& rowValues) const {
    const std::vector<std::string> pkColumns = getPrimaryKeyColumns();
    const auto builder = createSQLBuilder(node_->getDatabaseType());
    std::vector<std::string> conditions;

    if (!pkColumns.empty()) {
        for (const auto& pkCol : pkColumns) {
            auto pkColIt = std::ranges::find(table_.columns, pkCol, &Column::name);
            if (pkColIt == table_.columns.end())
                continue;
            const int pkColIdx = static_cast<int>(std::distance(table_.columns.begin(), pkColIt));
            if (pkColIdx < 0 || pkColIdx >= static_cast<int>(rowValues.size()))
                continue;
            const std::string quotedCol = builder->quoteIdentifier(pkCol);
            const std::string& pkValue = rowValues[pkColIdx];
            if (isNullSentinel(pkValue)) {
                conditions.push_back(std::format("{} IS NULL", quotedCol));
            } else {
                conditions.push_back(
                    std::format("{} = {}", quotedCol, formatSqlLiteral(*pkColIt, pkValue)));
            }
        }
    } else {
        for (int colIdx = 0; colIdx < static_cast<int>(table_.columns.size()) &&
                             colIdx < static_cast<int>(rowValues.size());
             colIdx++) {
            const std::string quotedCol = builder->quoteIdentifier(table_.columns[colIdx].name);
            const std::string& condValue = rowValues[colIdx];
            if (isNullSentinel(condValue)) {
                conditions.push_back(std::format("{} IS NULL", quotedCol));
            } else {
                conditions.push_back(std::format(
                    "{} = {}", quotedCol, formatSqlLiteral(table_.columns[colIdx], condValue)));
            }
        }
    }

    std::string expr;
    for (size_t i = 0; i < conditions.size(); ++i) {
        if (i > 0)
            expr += " AND ";
        expr += conditions[i];
    }
    return expr;
}

bool TableViewerTab::hasPendingChanges() const {
    if (std::ranges::any_of(rowsPendingDelete, [](bool value) { return value; }))
        return true;
    if (std::ranges::any_of(isNewRow, [](bool value) { return value; }))
        return true;
    return std::ranges::any_of(editedCells, [](const auto& row) {
        return std::ranges::any_of(row, [](bool value) { return value; });
    });
}

std::vector<std::string> TableViewerTab::generateUpdateSQL() {
    std::vector<std::string> sqlStatements;

    const auto builder = createSQLBuilder(node_->getDatabaseType());

    std::cout << "Generating UPDATE SQL for table: " << table_.name << std::endl;
    const std::vector<std::string> pkColumns = getPrimaryKeyColumns();
    std::cout << "Primary key columns: ";
    for (const auto& pk : pkColumns) {
        std::cout << pk << " ";
    }
    std::cout << std::endl;

    const std::string tableRef = buildTableRef();

    for (int rowIdx = 0; rowIdx < static_cast<int>(rowsPendingDelete.size()); ++rowIdx) {
        if (!rowsPendingDelete[rowIdx] || rowIdx >= static_cast<int>(originalData.size())) {
            continue;
        }
        const std::string whereExpr = buildRowWhere(originalData[rowIdx]);
        if (!whereExpr.empty()) {
            sqlStatements.push_back(builder->deleteRow(tableRef, whereExpr) + ";");
        }
    }

    // Process each edited cell
    for (int rowIdx = 0; rowIdx < editedCells.size(); rowIdx++) {
        if (rowIdx < static_cast<int>(rowsPendingDelete.size()) && rowsPendingDelete[rowIdx]) {
            continue;
        }
        // Generate INSERT for newly added rows
        if (rowIdx < static_cast<int>(isNewRow.size()) && isNewRow[rowIdx]) {
            std::vector<std::string> insertCols;
            std::vector<std::string> insertVals;
            insertCols.reserve(table_.columns.size());
            insertVals.reserve(table_.columns.size());
            for (size_t colIdx = 0; colIdx < table_.columns.size(); colIdx++) {
                insertCols.push_back(table_.columns[colIdx].name);
                const std::string& val = tableData[rowIdx][colIdx];
                insertVals.push_back(val.empty() ? "NULL"
                                                 : formatSqlLiteral(table_.columns[colIdx], val));
            }
            sqlStatements.push_back(builder->insertRow(tableRef, insertCols, insertVals) + ";");
            continue;
        }

        for (int colIdx = 0; colIdx < editedCells[rowIdx].size(); colIdx++) {
            if (!editedCells[rowIdx][colIdx]) {
                continue;
            }
            const std::string& columnName = table_.columns[colIdx].name;
            const std::string& newValue = tableData[rowIdx][colIdx];
            const std::vector<std::pair<std::string, std::string>> assignments = {
                {columnName, formatSqlLiteral(table_.columns[colIdx], newValue)}};
            sqlStatements.push_back(
                builder->updateRow(tableRef, assignments, buildRowWhere(originalData[rowIdx])) +
                ";");
        }
    }

    return sqlStatements;
}

void TableViewerTab::showSaveConfirmationDialog() {
    if (!showSaveDialog) {
        return;
    }

    const auto& colors = Application::getInstance().getCurrentColors();

    // Only open popup once when dialog first shows
    if (!dialogOpened) {
        // Join all statements into one editable block
        std::string combined;
        for (size_t i = 0; i < pendingUpdateSQL.size(); i++) {
            if (i > 0)
                combined += "\n\n";
            combined += pendingUpdateSQL[i];
        }
        saveDialogEditor_.SetLanguage(dearsql::TextEditor::Language::SQL);
        saveDialogEditor_.SetShowLineNumbers(true);
        saveDialogEditor_.SetReadOnly(false);
        saveDialogEditor_.SetText(combined);
        saveDialogEditor_.SetFocus();
        startDeleteImpact();

        ImGui::SetNextWindowSize(imshell::FitScreen(ImVec2(760, 520)), ImGuiCond_Always);
        ImGui::OpenPopup("Confirm Save Changes");
        dialogOpened = true;
    }

    // Sync palette with current theme every frame
    saveDialogEditor_.SetPalette(
        dearsql::TextEditor::FromTheme(Application::getInstance().getCurrentColors()));

    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(16, 16));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, Theme::Radius::Md);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 1.0f);
    ImGui::PushStyleColor(ImGuiCol_PopupBg, colors.background);
    ImGui::PushStyleColor(ImGuiCol_ModalWindowDimBg, ImVec4(0, 0, 0, 0.55f));
    ImGui::PushStyleColor(ImGuiCol_Border, colors.border);

    if (ImGui::BeginPopupModal("Confirm Save Changes", nullptr,
                               ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoMove)) {
        // Header
        ImGui::PushStyleColor(ImGuiCol_Text, colors.mutedForeground);
        ImGui::TextUnformatted("Review and edit the SQL before executing.");
        ImGui::PopStyleColor();
        ImGui::Dummy(ImVec2(0, Theme::Spacing::S));
        renderDeleteImpact();

        // Editor area
        const float footerH = ImGui::GetFrameHeightWithSpacing() + Theme::Spacing::M * 2;
        const float editorH = ImGui::GetContentRegionAvail().y - footerH;
        saveDialogEditor_.Render("##save_sql_editor", ImVec2(-1, editorH), true);

        ImGui::Dummy(ImVec2(0, Theme::Spacing::M));
        ImGui::Separator();
        ImGui::Dummy(ImVec2(0, Theme::Spacing::S));

        // Buttons
        ImGui::PushStyleVar(ImGuiStyleVar_FramePadding,
                            ImVec2(Theme::Spacing::L, Theme::Spacing::S));
        ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, 0.0f);
        ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, 0.0f);

        if (sqlExecutionOp.isRunning()) {
            ImGui::BeginDisabled();
            imshell::Button(ICON_FA_PLAY " Execute", imshell::ButtonVariant::Primary);
            ImGui::EndDisabled();

            ImGui::SameLine(0, Theme::Spacing::M);
            imshell::Spinner("##spinner", 7.0f, 2, ImGui::GetColorU32(colors.primary));
            ImGui::SameLine(0, Theme::Spacing::S);
            ImGui::PushStyleColor(ImGuiCol_Text, colors.mutedForeground);
            ImGui::TextUnformatted("Executing...");
            ImGui::PopStyleColor();
        } else {
            if (imshell::Button(ICON_FA_PLAY " Execute", imshell::ButtonVariant::Primary)) {
                const std::string editedSQL = saveDialogEditor_.GetText();
                sqlExecutionOp.start([node = node_, keep = keepOwnerAlive(node_),
                                      editedSQL]() -> std::pair<bool, std::string> {
                    if (!node) {
                        return {false, "Error: Database does not support query execution"};
                    }
                    spdlog::debug("Executing SQL: {}", editedSQL);
                    const auto result = node->executeQuery(editedSQL);
                    if (!result.success()) {
                        spdlog::error("SQL execution failed: {}", result.errorMessage());
                        return {false, "Error: " + result.errorMessage()};
                    }
                    return {true, {}};
                });
            }

            ImGui::SameLine(0, Theme::Spacing::M);

            if (imshell::Button(ICON_FA_XMARK " Cancel")) {
                showSaveDialog = false;
                pendingUpdateSQL.clear();
                deleteImpactOp_.detach(); // its counts are for this dialog only
                deleteImpact_.reset();
                dialogOpened = false;
            }
        }

        ImGui::PopStyleVar(3);
        ImGui::EndPopup();
    } else if (!ImGui::IsPopupOpen("Confirm Save Changes")) {
        showSaveDialog = false;
        pendingUpdateSQL.clear();
        deleteImpactOp_.detach(); // its counts are for this dialog only
        deleteImpact_.reset();
        dialogOpened = false;
    }

    ImGui::PopStyleColor(3);
    ImGui::PopStyleVar(3);
}

void TableViewerTab::checkSQLExecutionStatus() {
    sqlExecutionOp.check([this](std::pair<bool, std::string> result) {
        auto [success, errorMessage] = result;

        if (success) {
            showSaveDialog = false;
            pendingUpdateSQL.clear();
            deleteImpactOp_.detach(); // its counts are for this dialog only
            deleteImpact_.reset();
            dialogOpened = false;
            refreshData();
        } else {
            std::cerr << "Failed to execute SQL statements: " << errorMessage << std::endl;
        }
    });
}

void TableViewerTab::setFilter(const std::string& expression) {
    std::strncpy(filterBuffer, expression.c_str(), sizeof(filterBuffer) - 1);
    filterBuffer[sizeof(filterBuffer) - 1] = '\0';

    // a tab opened by following a foreign key already has its unfiltered first
    // load in flight, and AsyncOperation::start() refuses a second one. drop it
    // so the filtered load is the one that lands, not the full table
    if (dataLoadOp.isRunning()) {
        dataLoadOp.cancel();
    }

    applyFilter();
}

void TableViewerTab::applyFilter() {
    std::string newFilter = std::string(filterBuffer);

    // Trim whitespace
    newFilter.erase(0, newFilter.find_first_not_of(" \t\n\r"));
    newFilter.erase(newFilter.find_last_not_of(" \t\n\r") + 1);

    // Check if filter actually changed
    if (newFilter == currentFilter) {
        return;
    }

    currentFilter = newFilter;
    filterChanged = true;

    // Reset to first page when filter changes
    currentPage = 0;

    // Clear selection when filter changes
    selectedRow = -1;
    selectedCol = -1;

    // Clear any error states
    hasLoadingError = false;
    loadingError.clear();

    // Reload data with new filter
    loadDataAsync();
}

void TableViewerTab::initializeTableRenderer() {
    // Initialize table renderer with editable configuration
    TableRenderer::Config config;
    // a read-only connection browses but never edits
    readOnlyConnection_ = ReadOnly::isReadOnly(node_);
    config.allowEditing = !readOnlyConnection_;
    config.showRowNumbers = true;
    config.minHeight = 200.0f;

    tableRenderer = std::make_unique<TableRenderer>(config);

    // Set up callbacks
    tableRenderer->setOnCellEdit([this](int row, int col, const std::string& newValue) {
        // a reload may have replaced the rows under the edit
        if (row < 0 || row >= static_cast<int>(tableData.size()) || col < 0 ||
            col >= static_cast<int>(tableData[row].size()))
            return;
        // empty edit on a null cell means no change
        if (newValue.empty() && isNullSentinel(tableData[row][col])) {
            return;
        }
        if (newValue != tableData[row][col]) {
            tableData[row][col] = newValue;
            hasChanges = true;

            // Mark cell as edited
            if (row < editedCells.size() && col < editedCells[row].size()) {
                editedCells[row][col] = true;
            }
        }
    });

    tableRenderer->setOnCellSelect([this](int row, int col) { selectCell(row, col); });
    tableRenderer->setCellEditableCallback([this](int row, int) {
        return row < 0 || row >= static_cast<int>(rowsPendingDelete.size()) ||
               !rowsPendingDelete[row];
    });

    // Sort callback
    tableRenderer->setOnSortChanged(
        [this](int col, const std::string& colName, SortDirection direction) {
            sortColumn = col;
            sortColumnName = colName;
            sortDirection = direction;

            // Reset to first page when sort changes
            currentPage = 0;

            // Clear selection
            selectedRow = -1;
            selectedCol = -1;

            // Reload data with new sort
            loadDataAsync();
        });

    // nullable check for "Set NULL" context menu
    tableRenderer->setColumnNullableCallback([this](int col) -> bool {
        if (col < 0 || col >= static_cast<int>(table_.columns.size()))
            return false;
        return !table_.columns[col].isNotNull;
    });

    tableRenderer->setOnSetNull([this](int row, int col) {
        if (row < 0 || row >= static_cast<int>(tableData.size()) || col < 0 ||
            col >= static_cast<int>(tableData[row].size()))
            return;
        if (isNullSentinel(tableData[row][col]))
            return;

        tableData[row][col] = std::string(NULL_SENTINEL);
        hasChanges = true;
        if (row < static_cast<int>(editedCells.size()) &&
            col < static_cast<int>(editedCells[row].size())) {
            editedCells[row][col] = true;
        }
    });

    tableRenderer->setOnFilterByValue([this](int row, int col, const std::string& value) {
        if (row < 0 || row >= static_cast<int>(tableData.size()) || col < 0 ||
            col >= static_cast<int>(table_.columns.size())) {
            return;
        }

        const auto builder = createSQLBuilder(node_->getDatabaseType());
        const std::string quotedCol = builder->quoteIdentifier(table_.columns[col].name);
        std::string predicate;
        if (isNullSentinel(value)) {
            predicate = std::format("{} IS NULL", quotedCol);
        } else {
            predicate =
                std::format("{} = {}", quotedCol, formatSqlLiteral(table_.columns[col], value));
        }

        const std::string nextFilter = currentFilter.empty()
                                           ? predicate
                                           : std::format("({}) AND ({})", currentFilter, predicate);
        std::strncpy(filterBuffer, nextFilter.c_str(), sizeof(filterBuffer) - 1);
        filterBuffer[sizeof(filterBuffer) - 1] = '\0';
        applyFilter();
    });

    tableRenderer->setOnDeleteRow([this](int row) { deleteRows({row}); });

    tableRenderer->setForeignKeyTargetCallback([this](int col) -> std::string {
        const auto* fk = foreignKeyForColumn(col);
        return fk ? fk->targetTable : std::string{};
    });

    tableRenderer->setOnFollowForeignKey([this](int row, int col) { followForeignKey(row, col); });
}

// scan foreignKeys rather than foreignKeysByColumn: only the file backends build
// the lookup map, but every backend that has fks fills the vector
const ForeignKey* TableViewerTab::foreignKeyForColumn(int col) const {
    if (col < 0 || col >= static_cast<int>(table_.columns.size())) {
        return nullptr;
    }
    const std::string& colName = table_.columns[col].name;
    for (const auto& fk : table_.foreignKeys) {
        if (fk.sourceColumn == colName) {
            return &fk;
        }
    }
    return nullptr;
}

void TableViewerTab::followForeignKey(int row, int col) {
    const auto* fk = foreignKeyForColumn(col);
    if (fk == nullptr || node_ == nullptr || row < 0 || row >= static_cast<int>(tableData.size()) ||
        col < 0 || col >= static_cast<int>(tableData[row].size())) {
        return;
    }

    const std::string& value = tableData[row][col];
    if (isNullSentinel(value)) {
        return;
    }

    // the target has to be loaded already; the sidebar loads tables on connect
    const auto& tables = node_->getTables();
    const auto it =
        std::ranges::find_if(tables, [&](const Table& t) { return t.name == fk->targetTable; });
    if (it == tables.end()) {
        spdlog::warn("follow fk: target table '{}' not loaded", fk->targetTable);
        return;
    }

    const auto builder = createSQLBuilder(node_->getDatabaseType());

    // a composite key is stored as one entry per column sharing a constraint
    // name, and the referenced columns are unique only as a group, so every pair
    // has to go into the filter. backends that leave the name empty (sqlite
    // synthesises a per-column one) fall back to this column alone
    std::vector<const ForeignKey*> constraint{fk};
    if (!fk->name.empty()) {
        constraint.clear();
        for (const auto& candidate : table_.foreignKeys) {
            if (candidate.name == fk->name) {
                constraint.push_back(&candidate);
            }
        }
    }

    std::string filter;
    for (const ForeignKey* part : constraint) {
        const auto sourceCol = std::ranges::find_if(
            table_.columns, [&](const Column& c) { return c.name == part->sourceColumn; });
        if (sourceCol == table_.columns.end()) {
            continue;
        }
        const auto sourceIdx = std::distance(table_.columns.begin(), sourceCol);
        if (sourceIdx >= static_cast<long>(tableData[row].size())) {
            continue;
        }
        const std::string& partValue = tableData[row][sourceIdx];

        // quote against the target's column type, not this table's
        const auto targetCol = std::ranges::find_if(
            it->columns, [&](const Column& c) { return c.name == part->targetColumn; });
        const std::string literal = targetCol != it->columns.end()
                                        ? formatSqlLiteral(*targetCol, partValue)
                                        : std::format("'{}'", partValue);

        if (!filter.empty()) {
            filter += " AND ";
        }
        filter += std::format("{} = {}", builder->quoteIdentifier(part->targetColumn), literal);
    }

    if (filter.empty()) {
        return;
    }

    // this runs from the cell context menu, i.e. inside this tab's own render.
    // opening the tab here would push onto TabManager::tabs while renderTabs()
    // still holds an iterator into it, so defer to after the loop. captured by
    // value: this tab may be gone by the time it runs
    Application::getInstance().getTabManager()->deferAfterRender(
        [node = node_, target = *it, filter] {
            auto* tabManager = Application::getInstance().getTabManager();
            const auto tab = tabManager->createTableViewerTab(node, target);
            if (const auto viewer = std::dynamic_pointer_cast<TableViewerTab>(tab)) {
                viewer->setFilter(filter);
            }
        });
}

void TableViewerTab::initializeFilterAutoComplete() {
    AutoCompleteInput::Config config;
    config.hint = "e.g. id = 1 and name LIKE 'john%'";
    config.width = 400.0f;
    config.onSubmit = [this]() { applyFilter(); };
    config.endIcon = ICON_FA_MAGNIFYING_GLASS;
    config.onEndIconClick = [this]() { applyFilter(); };

    // Initialize with SQL keywords
    config.keywords = {"AND", "OR",  "NOT",  "IN",   "LIKE",  "BETWEEN", "IS",   "NULL",  "EXISTS",
                       "ALL", "ANY", "SOME", "TRUE", "FALSE", "ASC",     "DESC", "LIMIT", "OFFSET"};

    // Add column names when they become available
    if (!table_.columns.empty()) {
        for (const auto& c : table_.columns)
            config.keywords.push_back(c.name);
    }

    filterAutoComplete = std::make_unique<AutoCompleteInput>(config);
}

void TableViewerTab::renderRightPanelToggleStrip(float stripWidth, float availableHeight) {
    const auto& colors = Application::getInstance().getCurrentColors();

    ImGui::PushStyleColor(ImGuiCol_ChildBg, colors.muted);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0, 0));
    if (ImGui::BeginChild("PanelToggleStrip", ImVec2(stripWidth, availableHeight),
                          ImGuiChildFlags_None)) {
        ImDrawList* drawList = ImGui::GetWindowDrawList();
        const ImVec2 stripPos = ImGui::GetCursorScreenPos();

        // Draw left borderline for the strip
        drawList->AddLine(stripPos, ImVec2(stripPos.x, stripPos.y + availableHeight),
                          ImGui::GetColorU32(colors.border), 1.0f);

        // "Panels" rotated label as a compact clickable tab at the top
        const auto label = "Inspector";
        const ImVec2 textSize = ImGui::CalcTextSize(label);
        constexpr float padding = 6.0f;
        // After rotation, text width becomes button height, text height becomes button width
        const float buttonW = stripWidth;
        const float buttonH = textSize.x + padding * 2.0f;

        // Clickable area for the "Panels" button
        ImGui::SetCursorScreenPos(ImVec2(stripPos.x, stripPos.y));
        ImGui::InvisibleButton("##toggle_inspector", ImVec2(buttonW, buttonH));
        const bool hovered = ImGui::IsItemHovered();
        if (ImGui::IsItemClicked()) {
            rightPanelOpen = !rightPanelOpen;
        }

        // Button background
        const ImVec2 btnMin = stripPos;
        const ImVec2 btnMax(stripPos.x + buttonW, stripPos.y + buttonH);
        if (rightPanelOpen) {
            drawList->AddRectFilled(btnMin, btnMax, ImGui::GetColorU32(colors.accent));
        } else if (hovered) {
            drawList->AddRectFilled(btnMin, btnMax, ImGui::GetColorU32(colors.accent));
        }

        // Bottom border of the button area
        drawList->AddLine(ImVec2(btnMin.x, btnMax.y), btnMax, ImGui::GetColorU32(colors.border),
                          1.0f);

        // Draw rotated text centered in the button area
        // Push full-screen clip rect so text isn't clipped before rotation
        const float cx = stripPos.x + buttonW * 0.5f;
        const float cy = stripPos.y + buttonH * 0.5f;
        const float textX = cx - textSize.x * 0.5f;
        const float textY = cy - textSize.y * 0.5f;

        drawList->PushClipRectFullScreen();
        const int vtxBegin = drawList->VtxBuffer.Size;
        drawList->AddText(ImVec2(textX, textY),
                          ImGui::GetColorU32(hovered ? colors.foreground : colors.mutedForeground), label);
        const int vtxEnd = drawList->VtxBuffer.Size;

        // Rotate all text vertices 90 degrees (top-to-bottom reading) around center
        for (int i = vtxBegin; i < vtxEnd; i++) {
            ImDrawVert& v = drawList->VtxBuffer[i];
            const float dx = v.pos.x - cx;
            const float dy = v.pos.y - cy;
            v.pos.x = cx - dy;
            v.pos.y = cy + dx;
        }
        drawList->PopClipRect();
    }
    ImGui::EndChild();
    ImGui::PopStyleVar();
    ImGui::PopStyleColor();
}

void TableViewerTab::renderRightPanel(float panelWidth, float availableHeight) {
    const auto& colors = Application::getInstance().getCurrentColors();

    ImGui::PushStyleColor(ImGuiCol_ChildBg, colors.sidebar);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(8, 8));
    if (ImGui::BeginChild("RightPanel", ImVec2(panelWidth, availableHeight),
                          ImGuiChildFlags_Borders)) {
        // Resize handle on the left edge of the panel
        {
            constexpr float handleWidth = 4.0f;
            const ImVec2 panelPos = ImGui::GetWindowPos();
            const ImVec2 handleMin(panelPos.x, panelPos.y);

            ImGui::SetCursorScreenPos(handleMin);
            ImGui::InvisibleButton("##resize_handle", ImVec2(handleWidth, availableHeight));
            if (ImGui::IsItemHovered() || ImGui::IsItemActive()) {
                ImGui::SetMouseCursor(ImGuiMouseCursor_ResizeEW);
            }
            if (ImGui::IsItemActive() && ImGui::IsMouseDragging(ImGuiMouseButton_Left)) {
                rightPanelWidth -= ImGui::GetIO().MouseDelta.x;
                rightPanelWidth = std::clamp(rightPanelWidth, 200.0f, 600.0f);
            }

            // Reset cursor to after the handle for normal content
            ImGui::SetCursorPos(ImVec2(0, 0));
        }

        // tabs touch; imgui lays them out in the first BeginTabItem, so keep it pushed till then
        ImGui::PushStyleVar(ImGuiStyleVar_ItemInnerSpacing,
                            ImVec2(0.0f, ImGui::GetStyle().ItemInnerSpacing.y));
        if (!ImGui::BeginTabBar("##panel_tabs")) {
            ImGui::PopStyleVar();
        } else {
            const bool valueOpen = ImGui::BeginTabItem("Value");
            ImGui::PopStyleVar();
            if (valueOpen) {
                activeRightPanelTab = 0;
                renderValueTab();
                ImGui::EndTabItem();
            }
            if (ImGui::BeginTabItem("Metadata")) {
                activeRightPanelTab = 1;
                renderMetadataTab();
                ImGui::EndTabItem();
            }
            if (hasDdl() && ImGui::BeginTabItem("DDL")) {
                activeRightPanelTab = 2;
                renderDdlTab();
                ImGui::EndTabItem();
            }
            if (hasProfile() && ImGui::BeginTabItem("Profile")) {
                activeRightPanelTab = 3;
                renderProfileTab();
                ImGui::EndTabItem();
            }
            ImGui::EndTabBar();
        }
    }
    ImGui::EndChild();
    ImGui::PopStyleVar();
    ImGui::PopStyleColor();
}

void TableViewerTab::syncValuePanelBuffer() {
    // Check if selection changed
    bool selectionChanged = (selectedRow != lastSyncedRow || selectedCol != lastSyncedCol);

    // Also detect if the cell value was edited externally (e.g., inline editing in table)
    bool valueChanged = false;
    if (!selectionChanged && selectedRow >= 0 && selectedCol >= 0 &&
        selectedRow < static_cast<int>(tableData.size()) &&
        selectedCol < static_cast<int>(table_.columns.size())) {
        const std::string& currentValue = tableData[selectedRow][selectedCol];
        const std::string bufStr(valuePanelBuffer);
        // empty buffer matches null sentinel; bool sentinels always match (handled separately)
        bool matches = (bufStr == currentValue) ||
                       (bufStr.empty() && isNullSentinel(currentValue)) ||
                       isBoolSentinel(currentValue);
        if (!valuePanelBufferDirty && !matches) {
            valueChanged = true;
        }
    }

    if (selectionChanged || valueChanged) {
        lastSyncedRow = selectedRow;
        lastSyncedCol = selectedCol;
        valuePanelBufferDirty = false;

        if (selectedRow >= 0 && selectedCol >= 0 &&
            selectedRow < static_cast<int>(tableData.size()) &&
            selectedCol < static_cast<int>(table_.columns.size())) {
            const std::string& value = tableData[selectedRow][selectedCol];
            if (isNullSentinel(value)) {
                valuePanelBuffer[0] = '\0';
            } else {
                std::strncpy(valuePanelBuffer, value.c_str(), sizeof(valuePanelBuffer) - 1);
                valuePanelBuffer[sizeof(valuePanelBuffer) - 1] = '\0';
            }
        } else {
            valuePanelBuffer[0] = '\0';
        }
    }
}

void TableViewerTab::renderValueTab() {
    const auto& colors = Application::getInstance().getCurrentColors();

    syncValuePanelBuffer();

    if (selectedRow < 0 || selectedCol < 0 || selectedRow >= static_cast<int>(tableData.size()) ||
        selectedCol >= static_cast<int>(table_.columns.size())) {
        ImGui::TextColored(colors.mutedForeground, "Select a cell to view its value.");
        return;
    }

    // Header: column name and row info
    ImGui::TextColored(colors.primary, "%s", table_.columns[selectedCol].name.c_str());
    ImGui::SameLine();
    ImGui::TextColored(colors.mutedForeground, "(Row %d)", currentPage * rowsPerPage + selectedRow + 1);
    ImGui::Separator();

    // boolean cells: show a checkbox instead of the text editor
    const std::string& cellValue = tableData[selectedRow][selectedCol];
    if (isBoolSentinel(cellValue)) {
        bool checked = boolSentinelValue(cellValue);
        if (ImGui::Checkbox("##value_panel_bool", &checked)) {
            tableData[selectedRow][selectedCol] =
                std::string(checked ? BOOL_TRUE_SENTINEL : BOOL_FALSE_SENTINEL);
            if (selectedRow < static_cast<int>(editedCells.size()) &&
                selectedCol < static_cast<int>(editedCells[selectedRow].size())) {
                editedCells[selectedRow][selectedCol] = true;
            }
            hasChanges = true;
        }
        ImGui::SameLine();
        ImGui::Text("%s", checked ? "true" : "false");
        return;
    }

    // Multiline text editor for the cell value
    const float availH = ImGui::GetContentRegionAvail().y -
                         (valuePanelBufferDirty ? ImGui::GetFrameHeightWithSpacing() + 4.0f : 0.0f);
    if (ImGui::InputTextMultiline("##value_panel_edit", valuePanelBuffer, sizeof(valuePanelBuffer),
                                  ImVec2(-1, availH))) {
        // Check if user modified the buffer
        const std::string& currentValue = tableData[selectedRow][selectedCol];
        const std::string bufStr(valuePanelBuffer);
        // empty buffer on a null cell means no change
        if (bufStr.empty() && isNullSentinel(currentValue)) {
            valuePanelBufferDirty = false;
        } else {
            valuePanelBufferDirty = (bufStr != currentValue);
        }
    }

    // Apply / Revert buttons when buffer is dirty
    if (valuePanelBufferDirty) {
        if (imshell::Button("Apply", imshell::ButtonVariant::Primary)) {
            tableData[selectedRow][selectedCol] = std::string(valuePanelBuffer);
            if (selectedRow < static_cast<int>(editedCells.size()) &&
                selectedCol < static_cast<int>(editedCells[selectedRow].size())) {
                editedCells[selectedRow][selectedCol] = true;
            }
            hasChanges = true;
            valuePanelBufferDirty = false;
        }

        ImGui::SameLine();

        if (imshell::Button("Revert", imshell::ButtonVariant::Destructive)) {
            // Restore from current cell value
            const std::string& currentValue = tableData[selectedRow][selectedCol];
            if (isNullSentinel(currentValue)) {
                valuePanelBuffer[0] = '\0';
            } else {
                std::strncpy(valuePanelBuffer, currentValue.c_str(), sizeof(valuePanelBuffer) - 1);
                valuePanelBuffer[sizeof(valuePanelBuffer) - 1] = '\0';
            }
            valuePanelBufferDirty = false;
        }
    }
}

// tables only: views, materialized views, MongoDB collections and Redis keys have
// no CREATE TABLE
bool TableViewerTab::hasDdl() const {
    if (!node_ || !dynamic_cast<ITableDataProvider*>(node_))
        return false;
    const auto type = node_->getDatabaseType();
    if (type == DatabaseType::MONGODB || type == DatabaseType::REDIS)
        return false;
    return std::ranges::any_of(node_->getTables(),
                               [&](const Table& t) { return t.name == table_.name; });
}

void TableViewerTab::startDdlLoad() {
    auto* provider = dynamic_cast<ITableDataProvider*>(node_);
    if (!provider || ddlOp_.isRunning())
        return;
    ddlRequested_ = true;
    ddlOp_.start([provider, table = table_, keep = keepOwnerAlive(node_)] {
        return provider->getTableDdl(table);
    });
}

void TableViewerTab::renderDdlTab() {
    const auto& colors = Application::getInstance().getCurrentColors();
    if (!ddlRequested_) {
        ddlEditor_.SetLanguage(dearsql::TextEditor::Language::SQL);
        ddlEditor_.SetShowLineNumbers(false);
        ddlEditor_.SetReadOnly(true);
        startDdlLoad();
    }
    ddlOp_.check([this](std::pair<bool, std::string> result) {
        ddlError_ = result.first ? "" : std::move(result.second);
        ddlEditor_.SetText(result.first ? result.second : "");
    });

    if (ddlOp_.isRunning()) {
        imshell::Spinner("##ddl_spinner", 6.0f, 2, ImGui::GetColorU32(colors.primary));
        ImGui::SameLine();
        ImGui::TextColored(colors.mutedForeground, "Reading DDL...");
        return;
    }
    // same buttons as the settings dialog
    ImGui::Dummy(ImVec2(0, Theme::Spacing::XS));
    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(Theme::Spacing::M, Theme::Spacing::S));
    if (imshell::IconLabelButton(ICON_FA_COPY, "Copy"))
        ImGui::SetClipboardText(ddlEditor_.GetText().c_str());
    ImGui::SameLine(0, Theme::Spacing::M);
    if (imshell::IconLabelButton(ICON_FA_ROTATE, "Refresh"))
        startDdlLoad();
    ImGui::PopStyleVar();
    ImGui::Dummy(ImVec2(0, Theme::Spacing::XS));
    if (!ddlError_.empty()) {
        ImGui::PushTextWrapPos();
        ImGui::TextColored(colors.destructive, "%s", ddlError_.c_str());
        ImGui::PopTextWrapPos();
        return;
    }
    ddlEditor_.SetPalette(
        dearsql::TextEditor::FromTheme(Application::getInstance().getCurrentColors()));
    ddlEditor_.Render("##ddl_editor", ImVec2(-1, -1), false);
}

// sql engines with columns to profile (views too: it only reads)
bool TableViewerTab::hasProfile() const {
    return node_ && dearsql::profileSql(node_->getDatabaseType(), table_).has_value();
}

void TableViewerTab::startProfileLoad() {
    if (!node_ || profileOp_.isRunning())
        return;
    profileRequested_ = true;
    profileOp_.start([node = node_, table = table_, keep = keepOwnerAlive(node_)] {
        ProfileView v;
        const auto type = node->getDatabaseType();
        const auto r = node->executeQuery(*dearsql::profileSql(type, table), 1);
        if (!r.success() || r.statements.empty()) {
            v.error = r.success() ? "The profile query returned nothing." : r.errorMessage();
            return v;
        }
        v.profile = dearsql::parseProfile(type, table, r.statements.back());
        if (!v.profile) {
            v.error = "The profile query returned nothing.";
            return v;
        }
        // common values where there are few to show, for at most 10 columns
        int asked = 0;
        for (const auto& c : v.profile->columns) {
            if (asked == 10)
                break;
            if (c.distinct <= 0 || c.distinct >= c.nonNull || c.distinct > 20)
                continue;
            const auto col = std::ranges::find(table.columns, c.column, &Column::name);
            if (col == table.columns.end())
                continue;
            const auto sql = dearsql::topValuesSql(type, table, *col, 3);
            if (!sql)
                continue;
            ++asked;
            const auto top = node->executeQuery(*sql, 3);
            if (!top.success() || top.statements.empty())
                continue;
            for (const auto& row : top.statements.back().tableData)
                if (row.size() >= 2)
                    v.top[c.column].emplace_back(isNullSentinel(row[0])      ? "NULL"
                                                 : !isBoolSentinel(row[0])   ? row[0]
                                                 : boolSentinelValue(row[0]) ? "true"
                                                                             : "false",
                                                 row[1]);
        }
        return v;
    });
}

void TableViewerTab::renderProfileTab() {
    const auto& colors = Application::getInstance().getCurrentColors();
    if (!profileRequested_)
        startProfileLoad();
    profileOp_.check([this](ProfileView v) { profile_ = std::move(v); });

    if (profileOp_.isRunning()) {
        imshell::Spinner("##profile_spinner", 6.0f, 2, ImGui::GetColorU32(colors.primary));
        ImGui::SameLine();
        ImGui::TextColored(colors.mutedForeground, "Profiling columns...");
        return;
    }
    ImGui::Dummy(ImVec2(0, Theme::Spacing::XS));
    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(Theme::Spacing::M, Theme::Spacing::S));
    if (imshell::IconLabelButton(ICON_FA_ROTATE, "Refresh"))
        startProfileLoad();
    ImGui::PopStyleVar();
    ImGui::Dummy(ImVec2(0, Theme::Spacing::XS));
    ImGui::PushTextWrapPos();
    if (!profile_.error.empty() || !profile_.profile) {
        ImGui::TextColored(colors.destructive, "%s", profile_.error.c_str());
        ImGui::PopTextWrapPos();
        return;
    }
    const auto& p = *profile_.profile;
    if (p.sampled)
        ImGui::TextColored(colors.mutedForeground, "First %lld rows, not a random sample",
                           static_cast<long long>(p.rows));
    else
        ImGui::TextColored(colors.mutedForeground, "%lld rows", static_cast<long long>(p.rows));

    // tabs zero item spacing; a column per block, a gap between blocks
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(Theme::Spacing::S, Theme::Spacing::M));
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(Theme::Spacing::M, Theme::Spacing::XS));
    ImGui::BeginChild("##profile_columns", ImVec2(0, 0), ImGuiChildFlags_AlwaysUseWindowPadding);
    for (const auto& c : p.columns) {
        if (&c != &p.columns.front())
            ImGui::Dummy(ImVec2(0, Theme::Spacing::M));
        ImGui::TextUnformatted(c.column.c_str());
        ImGui::SameLine();
        ImGui::TextColored(colors.mutedForeground, "%s", c.type.c_str());
        const double nullPct =
            p.rows > 0 ? 100.0 * static_cast<double>(p.rows - c.nonNull) / p.rows : 0.0;
        std::string line = std::format("{:.0f}% null", nullPct);
        if (c.distinct >= 0)
            line += std::format(" · {} distinct", c.distinct);
        ImGui::TextColored(colors.mutedForeground, "%s", line.c_str());
        if (c.hasMinMax && !c.min.empty())
            ImGui::TextColored(colors.mutedForeground, "%s .. %s", c.min.c_str(), c.max.c_str());
        if (const auto it = profile_.top.find(c.column); it != profile_.top.end()) {
            std::string top;
            for (const auto& [value, n] : it->second) {
                std::string shown = value;
                if (shown.size() > 40) {
                    size_t cut = 40; // not inside a utf-8 sequence
                    while (cut > 0 && (static_cast<unsigned char>(shown[cut]) & 0xC0) == 0x80)
                        --cut;
                    shown = shown.substr(0, cut) + "...";
                }
                top += std::format("{}{} ({})", top.empty() ? "" : " · ", shown, n);
            }
            ImGui::TextColored(colors.mutedForeground, "%s", top.c_str());
        }
    }
    ImGui::EndChild();
    ImGui::PopStyleVar(2);
    ImGui::PopTextWrapPos();
}

void TableViewerTab::renderMetadataTab() {
    const auto& colors = Application::getInstance().getCurrentColors();

    if (table_.columns.empty()) {
        ImGui::TextColored(colors.mutedForeground, "No metadata available.");
        return;
    }

    // Filter input
    ImGui::SetNextItemWidth(-1);
    char filterBuf[128];
    std::strncpy(filterBuf, metadataFilter.c_str(), sizeof(filterBuf) - 1);
    filterBuf[sizeof(filterBuf) - 1] = '\0';
    if (ImGui::InputTextWithHint("##meta_filter", "Filter columns...", filterBuf,
                                 sizeof(filterBuf))) {
        metadataFilter = filterBuf;
    }

    ImGui::Separator();

    // Column metadata table
    if (ImGui::BeginTable("##MetadataColumns", 4,
                          ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersInnerH |
                              ImGuiTableFlags_ScrollY)) {
        ImGui::TableSetupColumn("Name", ImGuiTableColumnFlags_WidthStretch);
        ImGui::TableSetupColumn("Type", ImGuiTableColumnFlags_WidthFixed, 80.0f);
        ImGui::TableSetupColumn("Null", ImGuiTableColumnFlags_WidthFixed, 60.0f);
        ImGui::TableSetupColumn("PK", ImGuiTableColumnFlags_WidthFixed, 30.0f);
        ImGui::TableHeadersRow();

        // Convert filter to lowercase for case-insensitive matching
        std::string filterLower = metadataFilter;
        std::ranges::transform(filterLower, filterLower.begin(), ::tolower);

        for (const auto& col : table_.columns) {
            // Apply filter
            if (!filterLower.empty()) {
                std::string nameLower = col.name;
                std::ranges::transform(nameLower, nameLower.begin(), ::tolower);
                if (nameLower.find(filterLower) == std::string::npos) {
                    continue;
                }
            }

            ImGui::TableNextRow();

            // Name column - highlight if it matches selected column
            ImGui::TableSetColumnIndex(0);
            bool isSelectedColumn =
                (selectedCol >= 0 && selectedCol < static_cast<int>(table_.columns.size()) &&
                 table_.columns[selectedCol].name == col.name);
            if (isSelectedColumn) {
                ImGui::TextColored(colors.primary, "%s", col.name.c_str());
            } else {
                ImGui::Text("%s", col.name.c_str());
            }

            // Type column
            ImGui::TableSetColumnIndex(1);
            ImGui::TextColored(colors.mutedForeground, "%s", col.type.c_str());

            // Nullable column
            ImGui::TableSetColumnIndex(2);
            if (col.isNotNull) {
                ImGui::TextColored(colors.destructive, "NOT NULL");
            } else {
                ImGui::TextColored(colors.success, "NULL");
            }

            // PK column
            ImGui::TableSetColumnIndex(3);
            if (col.isPrimaryKey) {
                ImGui::TextColored(colors.hues.yellow, "PK");
            }
        }

        ImGui::EndTable();
    }
}

// the rows the pending deletes reach through foreign keys, counted off the ui thread. the
// effects and their queries come from the loaded catalog; only the counts hit the server
void TableViewerTab::startDeleteImpact() {
    deleteImpact_.reset();
    std::string where;
    for (size_t row = 0; row < rowsPendingDelete.size() && row < originalData.size(); ++row) {
        if (rowsPendingDelete[row]) {
            if (const std::string w = buildRowWhere(originalData[row]); !w.empty())
                where += (where.empty() ? "(" : " OR (") + w + ")";
        }
    }
    if (where.empty() || !node_)
        return;
    const auto type = node_->getDatabaseType();
    const auto& tables = node_->getTables();
    const std::string name = table_.name.substr(table_.name.find('.') + 1);
    const auto root = std::ranges::find(tables, name, &Table::name);
    auto effects =
        dearsql::deleteEffects(type, tables, root != tables.end() ? *root : table_, where);
    if (effects.empty())
        return;
    deleteImpactOp_.start(
        [node = node_, keep = keepOwnerAlive(node_), type, effects = std::move(effects)] {
            DeleteImpact impact;
            if (type == DatabaseType::SQLITE) {
                const auto r = node->executeQuery("PRAGMA foreign_keys");
                impact.enforced = !(r.success() && !r.empty() && !r[0].tableData.empty() &&
                                    r[0].tableData[0][0] == "0");
            }
            for (const auto& effect : effects) {
                DeleteImpact::Row row{effect};
                const auto r = node->executeQuery(effect.countSql);
                if (r.success() && !r.empty() && !r[0].tableData.empty() &&
                    !r[0].tableData[0].empty()) {
                    try {
                        row.count = std::stoll(r[0].tableData[0][0]);
                    } catch (const std::exception&) {
                        row.error = "unexpected count";
                    }
                } else {
                    row.error = r.errorMessage();
                }
                impact.rows.push_back(std::move(row));
            }
            return impact;
        });
}

void TableViewerTab::renderDeleteImpact() {
    deleteImpactOp_.check([this](DeleteImpact impact) { deleteImpact_ = std::move(impact); });
    const auto& colors = Application::getInstance().getCurrentColors();
    if (deleteImpactOp_.isRunning()) {
        imshell::Spinner("##impact_spinner", 6.0f, 2, ImGui::GetColorU32(colors.primary));
        ImGui::SameLine(0, Theme::Spacing::S);
        ImGui::PushStyleColor(ImGuiCol_Text, colors.mutedForeground);
        ImGui::TextUnformatted("Checking the rows that reference these...");
        ImGui::PopStyleColor();
        ImGui::Dummy(ImVec2(0, Theme::Spacing::S));
        return;
    }
    if (!deleteImpact_) {
        return;
    }
    const auto& impact = *deleteImpact_;
    bool any = false;
    if (!impact.enforced) {
        ImGui::PushStyleColor(ImGuiCol_Text, colors.hues.yellow);
        ImGui::TextWrapped("Foreign keys are off on this SQLite connection (PRAGMA foreign_keys), "
                           "so nothing below is cascaded or blocked: those rows are left "
                           "pointing at the deleted ones.");
        ImGui::PopStyleColor();
    }
    // what fails the delete first, then what it deletes (nearest first), then what it updates
    auto rank = [](const dearsql::DeleteEffect& e) {
        return e.action == "CASCADE" ? 1 : e.action.starts_with("SET") ? 2 : 0;
    };
    auto rows = impact.rows;
    std::ranges::stable_sort(rows, [&](const DeleteImpact::Row& a, const DeleteImpact::Row& b) {
        return std::pair(rank(a.effect), a.effect.depth) <
               std::pair(rank(b.effect), b.effect.depth);
    });
    for (const auto& row : rows) {
        const auto& e = row.effect;
        if (!row.error.empty()) {
            ImGui::PushStyleColor(ImGuiCol_Text, colors.mutedForeground);
            ImGui::TextWrapped("Could not count the rows in %s: %s", e.table.c_str(),
                               row.error.c_str());
            ImGui::PopStyleColor();
            continue;
        }
        if (row.count <= 0) {
            continue;
        }
        any = true;
        // through a cascade, two paths into one table count its rows twice: "up to"
        const std::string n = std::format("{}{} {}", e.depth > 1 ? "up to " : "", row.count,
                                          row.count == 1 ? "row" : "rows");
        const std::string via =
            e.depth > 1 ? std::format(" (via {})",
                                      e.path.substr(e.path.find(" > ") + 3,
                                                    e.path.rfind(" > ") - e.path.find(" > ") - 3))
                        : "";
        const bool one = row.count == 1;
        std::string text;
        ImVec4 color = colors.foreground;
        const char* icon = ICON_FA_TRASH_CAN;
        if (!impact.enforced) {
            text = std::format("{} in {} still {} at them ({})", n, e.table,
                               one ? "points" : "point", e.columns);
            icon = ICON_FA_LINK;
        } else if (e.action == "CASCADE") {
            text = std::format("{} in {} deleted too{}", n, e.table, via);
        } else if (e.action == "SET NULL" || e.action == "SET DEFAULT") {
            text = std::format("{} in {} {} {} set to {}{}", n, e.table, one ? "gets" : "get",
                               e.columns, e.action == "SET NULL" ? "NULL" : "its default", via);
            icon = ICON_FA_PEN;
        } else {
            text = std::format("{} in {} still {} them ({}): the delete will fail{}", n, e.table,
                               one ? "references" : "reference", e.action, via);
            color = colors.destructive;
            icon = ICON_FA_TRIANGLE_EXCLAMATION;
        }
        ImGui::PushStyleColor(ImGuiCol_Text, color);
        ImGui::TextWrapped("%s  %s", icon, text.c_str());
        ImGui::PopStyleColor();
    }
    if (!any && impact.enforced) {
        ImGui::PushStyleColor(ImGuiCol_Text, colors.mutedForeground);
        ImGui::TextUnformatted("No other rows reference the deleted ones.");
        ImGui::PopStyleColor();
    }
    ImGui::Dummy(ImVec2(0, Theme::Spacing::S));
}

std::optional<SavedTab> TableViewerTab::sessionState() const {
    SavedTab t;
    describeSessionNode(node_, t);
    t.kind = static_cast<int>(TabType::TABLE_VIEWER);
    t.name = getName();
    nlohmann::json state = {{"table", table_.name}, {"page", currentPage}};
    if (!currentFilter.empty())
        state["filter"] = currentFilter;
    if (sortDirection != SortDirection::None && !sortColumnName.empty()) {
        state["sort"] = sortColumnName;
        state["desc"] = sortDirection == SortDirection::Descending;
    }
    t.state = state.dump();
    return t;
}

void TableViewerTab::restoreView(const SavedTab& saved) {
    const auto state = nlohmann::json::parse(saved.state, nullptr, false);
    if (!state.is_object())
        return;
    const std::string filter = state.value("filter", "");
    const std::string sort = state.value("sort", "");
    const int page = std::max(0, state.value("page", 0));
    if (filter.empty() && sort.empty() && page == 0)
        return; // the constructor's load is the right one
    if (dataLoadOp.isRunning())
        dataLoadOp.cancel(); // that load, replaced by this one
    std::strncpy(filterBuffer, filter.c_str(), sizeof(filterBuffer) - 1);
    filterBuffer[sizeof(filterBuffer) - 1] = '\0';
    currentFilter = filter;
    filterChanged = true;
    for (size_t i = 0; i < table_.columns.size(); ++i) {
        if (table_.columns[i].name == sort) {
            sortColumn = static_cast<int>(i);
            sortColumnName = sort;
            sortDirection =
                state.value("desc", false) ? SortDirection::Descending : SortDirection::Ascending;
        }
    }
    currentPage = page;
    loadDataAsync();
}
