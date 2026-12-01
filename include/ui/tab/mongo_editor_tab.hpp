#pragma once

#include "database/async_helper.hpp"
#include "database/db.hpp"
#include "ui/tab/tab.hpp"
#include "ui/table_renderer.hpp"
#include "ui/text_editor.hpp"
#include <chrono>
#include <memory>
#include <string>

class MongoDBDatabaseNode;

class MongoEditorTab final : public Tab {
public:
    explicit MongoEditorTab(const std::string& name, MongoDBDatabaseNode* node);
    ~MongoEditorTab() override;

    void render() override;

    [[nodiscard]] MongoDBDatabaseNode* getDatabaseNode() const {
        return node_;
    }

    // session restore: the text and where it runs
    [[nodiscard]] std::optional<SavedTab> sessionState() const override;
    [[nodiscard]] std::uint64_t draftRevision() const override {
        return draftRevision_;
    }
    [[nodiscard]] std::optional<std::string> draft() const override;
    void setText(const std::string& text);

private:
    std::string query_;
    std::uint64_t draftRevision_ = 0; // bumped with every text change
    MongoDBDatabaseNode* node_ = nullptr;
    dearsql::TextEditor editor_;

    // query result
    QueryResult queryResult_;
    // one grid per result, built when it first shows and dropped with the result
    mutable std::vector<std::unique_ptr<TableRenderer>> resultGrids_;
    std::string queryError_;
    std::chrono::milliseconds lastQueryDuration_{0};

    // async execution
    AsyncOperation<QueryResult> queryExecutionOp_;

    // splitter
    float splitterPosition_ = 0.4f;
    float totalContentHeight_ = 0.0f;
    int pendingEditorFocusFrames_ = 3;

    void startQueryExecutionAsync(const std::string& query);
    void checkQueryExecutionStatus();
    void cancelQueryExecution();

    void renderHeader() const;
    void renderToolbar();
    void renderQueryResults() const;
    void renderSingleResult(const StatementResult& r, size_t index) const;

    void formatJSON();

    void updateCompletionKeywords();
    bool completionKeywordsSet_ = false;
};
