#pragma once

#include "ui/tab/tab.hpp"
#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <string>

class FileDatabase;
class TableViewerTab;

// an excel workbook in one tab: a sheet viewer, with the sheets where a table viewer has
// data / json / chart. each sheet keeps its viewer (page, filter, sort) while the tab is open
class WorkbookTab final : public Tab {
public:
    WorkbookTab(const std::string& name, FileDatabase* file);

    [[nodiscard]] bool hasBottomBar() const override {
        return true;
    }
    [[nodiscard]] FileDatabase* file() const {
        return file_;
    }
    [[nodiscard]] const std::string& sheet() const {
        return sheet_;
    }
    void showSheet(const std::string& name);
    // the shown sheet's viewer, once it has been drawn
    [[nodiscard]] TableViewerTab* viewer() const;

    // session restore: the shown sheet and its filter, sort and page
    [[nodiscard]] std::optional<SavedTab> sessionState() const override;
    void restoreView(const SavedTab& saved);

    void render() override;

private:
    void renderSheetBar(float width);

    FileDatabase* file_;
    std::string sheet_; // empty: the first one
    std::map<std::string, std::shared_ptr<TableViewerTab>> viewers_;
    std::optional<SavedTab> pendingView_; // restored, for the sheet's viewer once it exists
    bool scrollToSheet_ = true;           // bring the shown sheet into view in the bar
    unsigned sheetBarId_ = 0;             // one bar for every sheet, so it keeps its scroll
    // what the sheet bar's width was measured for
    struct BarKey {
        const void* sheets = nullptr;
        std::size_t count = 0;
        float fontSize = 0, padding = 0;
        bool operator==(const BarKey&) const = default;
    };
    BarKey barKey_;
    float barWidth_ = 0;
    const TableViewerTab* seenViewer_ = nullptr;
    std::uint64_t seenRevision_ = 0;
};
