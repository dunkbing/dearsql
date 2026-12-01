#pragma once

#include "app_state.hpp"
#include "database/async_helper.hpp"
#include "database/db.hpp"
#include "ui/json_rows_view.hpp"
#include "ui/result_chart.hpp"
#include "ui/tab/tab.hpp"
#include "ui/table_renderer.hpp"
#include "ui/text_editor.hpp"
#include <array>
#include <chrono>
#include <dearsql/completion.hpp>
#include <dearsql/explain.hpp>
#include <dearsql/syntax.hpp>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>

// Forward declarations
class IDatabaseNode;
class IQueryExecutor;

class SQLEditorTab final : public Tab {
public:
    explicit SQLEditorTab(const std::string& name, IDatabaseNode* node,
                          const std::string& schemaName = "");

    ~SQLEditorTab() override;

    void render() override;

    // SQL Editor specific methods
    [[nodiscard]] const std::string& getQuery() const {
        return sqlQuery;
    }
    void setQuery(const std::string& query) {
        sqlQuery = query;
        ++draftRevision_;
        sqlEditor.SetText(query);
        scheduleSyntaxCheck();
    }
    // runs the whole text, as the Run button does with no selection
    void run() {
        startQueryExecutionAsync(sqlQuery);
    }
    [[nodiscard]] const std::string& getSelectedSchemaName() const {
        return selectedSchemaName;
    }
    void setSelectedSchemaName(const std::string& schemaName) {
        selectedSchemaName = schemaName;
    }
    void setSelectedTable(const std::string& tableName) {
        selectedTableName_ = tableName;
    }
    [[nodiscard]] IDatabaseNode* getDatabaseNode() const {
        return node_;
    }
    [[nodiscard]] const std::optional<dearsql::Plan>& getPlan() const {
        return plan_;
    }
    [[nodiscard]] const QueryResult& getQueryResult() const {
        return queryResult;
    }
    [[nodiscard]] const dearsql::TextEditor& getEditor() const {
        return sqlEditor;
    }

    // Script file association
    void loadFromScript(const SqlScript& script);
    [[nodiscard]] const std::string& getFilePath() const {
        return filePath_;
    }
    [[nodiscard]] int getScriptId() const {
        return scriptId_;
    }
    [[nodiscard]] bool hasUnsavedChanges() const override {
        return contentModified_;
    }

    // session restore (TabManager::syncSession)
    [[nodiscard]] std::optional<SavedTab> sessionState() const override;
    [[nodiscard]] std::uint64_t draftRevision() const override {
        return draftRevision_;
    }
    [[nodiscard]] std::optional<std::string> draft() const override;
    // a saved tab: script and draft now, the connection once the tab shows (never at launch)
    void restore(const SavedTab& saved);

private:
    struct NodeBinding {
        std::function<IDatabaseNode*()> resolveNode;
        std::function<IQueryExecutor*()> resolveExecutor;
    };

    std::string sqlQuery;
    IDatabaseNode* node_ = nullptr; // Database node implementing IDatabaseNode
    NodeBinding binding_;
    std::string selectedSchemaName; // Selected schema within the database (for postgres)
    dearsql::TextEditor sqlEditor;

    // Structured query result for table display
    QueryResult queryResult;
    // one grid per result, built when it first shows and dropped with the result: a grid
    // rebuilt every frame copied every row each time and forgot its selection
    mutable std::vector<std::unique_ptr<TableRenderer>> resultGrids_;
    std::string queryError;
    std::chrono::milliseconds lastQueryDuration{0};

    // Async query execution state
    AsyncOperation<QueryResult> queryExecutionOp_;
    // set by Cancel; the run stays on screen until the worker returns or we give up
    std::optional<std::chrono::steady_clock::time_point> cancelRequestedAt_;
    std::chrono::steady_clock::time_point lastCancelSent_;

    // query plan: the explain in flight, then its parsed result (shown instead of rows)
    struct PendingExplain {
        DatabaseType type;
        bool analyze;
    };
    std::optional<PendingExplain> pendingExplain_;
    std::optional<dearsql::Plan> plan_;
    mutable bool planRaw_ = false;
    mutable int resultView_ = 0; // 0 data, 1 json, 2 chart
    mutable JsonRowsView jsonView_;
    mutable ResultChart chart_;

public:
    [[nodiscard]] ResultChart& chart() const {
        return chart_;
    }
    [[nodiscard]] const JsonRowsView& jsonView() const {
        return jsonView_;
    }

private:
    bool explainAnalyze_ = false;
    void explainStatement();
    void showError(std::string message);

    // Splitter state for resizing between editor and results
    float splitterPosition = 0.4f;
    float totalContentHeight = 0.0f;

    // Helper methods for async execution
    // asks for :name values first when the text has any; runQueryNow takes it from there
    void startQueryExecutionAsync(const std::string& query,
                                  std::optional<PendingExplain> explain = std::nullopt);
    void runQueryNow(const std::string& query, std::optional<PendingExplain> explain);

    // query parameters: the query waiting on the prompt, and the values typed so far (kept
    // per tab, so a re-run starts from them)
    struct ParamPrompt {
        std::string query;
        std::vector<std::string> names;
        std::optional<PendingExplain> explain;
        int focus = 0; // the field to focus next frame, -1 none
    };
    std::optional<ParamPrompt> paramPrompt_;
    std::map<std::string, std::array<char, 512>> paramValues_;
    void renderParamPrompt();
    void checkQueryExecutionStatus();
    void cancelQueryExecution();

    // Render component helper methods
    void renderConnectionInfo();
    void renderConnectionInfoPostgres();
    void renderConnectionInfoMySQL();
    void renderConnectionInfoMSSQL();
    void renderConnectionInfoOracle();
    void renderConnectionInfoSQLite();
    void renderDatabaseCombo(const std::string& host, const char* label,
                             const std::string& currentName,
                             const std::vector<std::string>& dbNames,
                             const std::function<void(const std::string&)>& onSelect);
    void renderToolbar(bool narrow);
    float toolbarWidth_ = 0.0f;
    void renderQueryResults() const;
    void renderServerMessages() const;
    void renderSingleResult(const StatementResult& r, size_t index) const;
    // every result of the run into one workbook, a sheet each (desktop)
    void exportResultsToExcel() const;
    void renderTimingWaterfall() const;

    // Switch the active database node (clears results, resets autocomplete)
    void switchNode(IDatabaseNode* newNode);
    void bindNode(IDatabaseNode* node);
    void syncBoundNodePointer();

    // Formatting
    void formatSQL();
    void scheduleSyntaxCheck();
    void updateSyntaxDiagnostics();
    void showSyntaxError(const std::optional<dearsql::SyntaxError>& error);

    // Autocomplete: dearsql::complete over a catalog snapshot of the loaded nodes
    void updateCompletionCatalog();
    [[nodiscard]] dearsql::TextEditor::CompletionResponse
    provideCompletions(std::string_view content, int cursor) const;
    dearsql::CompletionCatalog completionCatalog_;
    dearsql::DatabaseType completionType_ = dearsql::DatabaseType::SQLITE;
    size_t completionSignature_ = 0;
    double lastCatalogCheck_ = 0.0;
    bool completionKeywordsSet_ = false;
    int pendingEditorFocusFrames_ = 3;

    struct SyntaxDiagnostic {
        bool active = false;
        bool advisory = true;
        int line = 0;
        int column = 0;
        std::string message;
    };
    SyntaxDiagnostic syntaxDiagnostic_;
    float syntaxCheckDelay_ = 0.0f;
    bool syntaxCheckPending_ = false;
    // sql server and cockroachdb check on the server: the text sent, and what came back
    AsyncOperation<std::pair<std::string, std::optional<dearsql::SyntaxError>>> serverSyntaxOp_;

    // Deferred database switch (PostgreSQL: waiting for schemas to load)
    std::string pendingDatabaseSwitch_;
    std::string selectedTableName_; // The currently selected table in the UI

    // Script persistence
    int scriptId_ = 0;
    std::string filePath_;
    std::string scriptName_;
    bool contentModified_ = false;
    std::uint64_t draftRevision_ = 0;
    // a restored tab waits for its connection: bound in render(), while it shows
    struct PendingBind {
        int connectionId = 0;
        std::string database;
        std::string schema;
    };
    std::optional<PendingBind> pendingBind_;
    std::string restoreStatus_;
    void bindRestored();
    bool renamingScript_ = false;
    bool renamingFocusNeeded_ = false; // request focus on the first rename frame
    char renameBuffer_[256] = {};

    void saveScript();
    void renderScriptHeader();
    [[nodiscard]] static std::string getDefaultScriptsDir();
    void persistScriptToAppState();
};
