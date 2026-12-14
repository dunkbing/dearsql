#pragma once

#include "ui/tab/tab.hpp"
#include <map>
#include <memory>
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
    void showSheet(const std::string& name) {
        sheet_ = name;
    }

    void render() override;

private:
    void renderSheetBar();

    FileDatabase* file_;
    std::string sheet_; // empty: the first one
    std::map<std::string, std::shared_ptr<TableViewerTab>> viewers_;
};
