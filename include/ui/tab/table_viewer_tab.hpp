#pragma once

#include "database/async_helper.hpp"
#include "ui/auto_complete_input.hpp"
#include "ui/json_rows_view.hpp"
#include "ui/result_chart.hpp"
#include "ui/tab/tab.hpp"
#include "ui/table_renderer.hpp"
#include "ui/text_editor.hpp"
#include <dearsql/delete_impact.hpp>
#include <dearsql/profile.hpp>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <vector>

// Forward declarations
class IDatabaseNode;

class TableViewerTab final : public Tab {
public:
    [[nodiscard]] bool hasBottomBar() const override {
        return true;
    }
    TableViewerTab(const std::string& name, std::string databasePath, Table table,
                   IDatabaseNode* node);
    ~TableViewerTab() override;

    void render() override;

    // Table Viewer specific methods
    [[nodiscard]] const std::string& getDatabasePath() const {
        return databasePath;
    }
    [[nodiscard]] const Table& getTable() const {
        return table_;
    }
    [[nodiscard]] IDatabaseNode* getDatabaseNode() const {
        return node_;
    }
    // replace the filter box contents and reload; used when arriving here by
    // following a foreign key
    void setFilter(const std::string& expression);
    [[nodiscard]] const std::string& getCurrentFilter() const {
        return currentFilter;
    }
    [[nodiscard]] int getTotalRows() const {
        return totalRows;
    }
    [[nodiscard]] bool isLoading() const {
        return dataLoadOp.isRunning();
    }
    [[nodiscard]] const std::string& getLoadingError() const {
        return loadingError;
    }

    // drawn instead of data / json / chart (a workbook's sheet bar), given the width paging
    // leaves it
    void setViewSwitcher(std::function<void(float)> draw) {
        viewSwitcher_ = std::move(draw);
    }

    // session restore: the table, filter, sort and page
    [[nodiscard]] std::optional<SavedTab> sessionState() const override;
    // a restored tab: the saved filter, sort and page instead of the first load
    void restoreView(const SavedTab& saved);

    void loadDataAsync();
    void checkAsyncLoadStatus();
    void nextPage();
    void previousPage();
    void firstPage();
    void lastPage();
    void refreshData();
    void saveChanges();
    void cancelChanges();
    void addRow();
    void deleteRows(const std::vector<int>& rows);
    void duplicateRow(int row);

    // SQL generation and confirmation dialog
    std::vector<std::string> generateUpdateSQL();
    [[nodiscard]] std::vector<std::string> getPrimaryKeyColumns() const;
    void showSaveConfirmationDialog();
    void checkSQLExecutionStatus();

    // delete preview: what the pending deletes do to the rows referencing them, counted when
    // the save dialog opens
    struct DeleteImpact {
        struct Row {
            dearsql::DeleteEffect effect;
            long long count = -1;
            std::string error;
        };
        std::vector<Row> rows;
        bool enforced = true; // false: sqlite with foreign_keys off
    };
    [[nodiscard]] const std::optional<DeleteImpact>& deleteImpact() const {
        return deleteImpact_;
    }

private:
    [[nodiscard]] const ForeignKey* foreignKeyForColumn(int col) const;
    void followForeignKey(int row, int col);

    bool readOnlyConnection_ = false;
    std::string databasePath;
    Table table_;
    IDatabaseNode* node_ = nullptr;
    std::vector<std::vector<std::string>> tableData;
    std::vector<std::vector<std::string>> originalData;
    std::vector<std::vector<bool>> editedCells;
    std::vector<bool> isNewRow;
    std::vector<bool> rowsPendingDelete;
    bool initialSelectionDone = false;
    int currentPage = 0;
    int rowsPerPage = 100;
    int totalRows = 0;

    // Async loading state. the worker returns everything by value and never touches
    // the tab, so closing the tab mid-query can detach it instead of joining
    struct LoadResult {
        std::vector<std::vector<std::string>> rows;
        int totalRows = -1; // -1: not counted, keep the last count
        std::string filter;
        std::string error;
    };
    bool hasLoadingError = false;
    std::string loadingError;
    AsyncOperation<LoadResult> dataLoadOp;
    // the filter totalRows was counted for: paging and sorting reuse the count
    std::optional<std::string> countedFilter_;
    bool reloadQueued_ = false; // a load asked for while one ran

    // Edit state
    int selectedRow = -1;
    int selectedCol = -1;
    bool hasChanges = false;

    // Save confirmation dialog state
    bool showSaveDialog = false;
    bool dialogOpened = false;
    std::vector<std::string> pendingUpdateSQL;
    dearsql::TextEditor saveDialogEditor_;

    // Async SQL execution state
    AsyncOperation<std::pair<bool, std::string>> sqlExecutionOp;

    AsyncOperation<DeleteImpact> deleteImpactOp_;
    std::optional<DeleteImpact> deleteImpact_;
    void startDeleteImpact();
    void renderDeleteImpact();

    // Table renderer
    std::unique_ptr<TableRenderer> tableRenderer;
    int dataView_ = 0; // 0 grid, 1 json, 2 chart
    std::function<void(float)> viewSwitcher_;
    JsonRowsView jsonView_;
    ResultChart chart_;

public:
    [[nodiscard]] const ResultChart& chart() const {
        return chart_;
    }
    [[nodiscard]] const JsonRowsView& jsonView() const {
        return jsonView_;
    }

private:
    float paginationWidth_ = 0.0f;

    // Filter functionality
    char filterBuffer[512] = {0};
    std::string currentFilter;
    bool filterChanged = false;
    std::unique_ptr<AutoCompleteInput> filterAutoComplete;

    // Sorting state
    int sortColumn = -1;
    std::string sortColumnName;
    SortDirection sortDirection = SortDirection::None;

    // Right panel state
    bool rightPanelOpen = false;
    float rightPanelWidth = 300.0f;
    int activeRightPanelTab = 0; // 0 = Value, 1 = Metadata, 2 = DDL, 3 = Profile
    char valuePanelBuffer[4096] = {0};
    bool valuePanelBufferDirty = false;
    int lastSyncedRow = -1;
    int lastSyncedCol = -1;
    // DDL tab: read once on first show, again on Refresh
    AsyncOperation<std::pair<bool, std::string>> ddlOp_;
    dearsql::TextEditor ddlEditor_;
    std::string ddlError_;
    bool ddlRequested_ = false;
    [[nodiscard]] bool hasDdl() const;
    void startDdlLoad();
    // Profile tab: nulls, distinct, min/max per column over the first 100,000 rows, and the
    // common values of low-cardinality columns. read once on first show, again on Refresh
    struct ProfileView {
        std::string error;
        std::optional<dearsql::TableProfile> profile;
        std::map<std::string, std::vector<std::pair<std::string, std::string>>> top;
    };
    AsyncOperation<ProfileView> profileOp_;
    ProfileView profile_;
    bool profileRequested_ = false;
    [[nodiscard]] bool hasProfile() const;
    void startProfileLoad();
    void renderProfileTab();

    // Helper methods
    void initializeTableRenderer();
    void selectCell(int row, int col);
    void applyFilter();
    void initializeFilterAutoComplete();
    [[nodiscard]] std::string buildTableRef() const;
    [[nodiscard]] std::string buildRowWhere(const std::vector<std::string>& rowValues) const;
    [[nodiscard]] bool hasPendingChanges() const;

    // Right panel methods
    void renderRightPanelToggleStrip(float stripWidth, float availableHeight);
    void renderRightPanel(float panelWidth, float availableHeight);
    void renderValueTab();
    void renderMetadataTab();
    void renderDdlTab();
    void syncValuePanelBuffer();
};
