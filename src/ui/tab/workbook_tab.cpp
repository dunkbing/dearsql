#include "ui/tab/workbook_tab.hpp"
#include "application.hpp"
#include "database/file_database.hpp"
#include "imgui.h"
#include "imshell/button.hpp"
#include "imshell/frames.hpp"
#include "themes.hpp"
#include "ui/tab/table_viewer_tab.hpp"
#include <algorithm>

WorkbookTab::WorkbookTab(const std::string& name, FileDatabase* file)
    : Tab(name, TabType::WORKBOOK), file_(file) {}

void WorkbookTab::render() {
    const auto& colors = Application::getInstance().getCurrentColors();

    // parsed on connect, off the ui thread
    if (!file_->isConnected()) {
        file_->checkConnectionStatusAsync();
        // a failed open stays failed until Retry: no attempt per frame on a broken file
        if (const auto error = file_->getLastConnectionError();
            !file_->isConnecting() && file_->hasAttemptedConnection() && !error.empty()) {
            ImGui::TextColored(colors.destructive, "%s", error.c_str());
            if (imshell::Button("Retry")) {
                file_->setLastConnectionError("");
                file_->startConnectionAsync();
            }
            return;
        }
        if (!file_->isConnecting())
            file_->startConnectionAsync();
        ImGui::TextUnformatted("Loading...");
        imshell::requestFrames();
        return;
    }
    if (!file_->isTablesLoaded() && !file_->isLoadingTables())
        file_->startTablesLoadAsync();
    file_->checkLoadingStatus();

    const auto& sheets = file_->getTables();
    if (sheets.empty()) {
        if (file_->isLoadingTables() || !file_->isTablesLoaded()) {
            ImGui::TextUnformatted("Loading...");
            imshell::requestFrames();
        } else if (!file_->getLastTablesError().empty()) {
            ImGui::TextColored(colors.destructive, "%s", file_->getLastTablesError().c_str());
        } else {
            ImGui::TextUnformatted("This workbook has no sheets.");
        }
        return;
    }

    auto it = std::ranges::find(sheets, sheet_, &Table::name);
    if (it == sheets.end()) {
        it = sheets.begin();
        sheet_ = it->name;
    }
    auto& viewer = viewers_[sheet_];
    if (!viewer) {
        viewer = std::make_shared<TableViewerTab>(sheet_, file_->getFullPath() + "." + sheet_, *it,
                                                  file_);
        viewer->setViewSwitcher([this] { renderSheetBar(); });
    }
    // per sheet, so the grids don't share scroll and column state
    ImGui::PushID(sheet_.c_str());
    viewer->render();
    ImGui::PopID();
}

void WorkbookTab::renderSheetBar() {
    // shortcut: no overflow handling, a workbook with many sheets pushes paging right; scroll
    // the bar when that shows up
    ImGui::PushID("##sheets");
    bool first = true;
    for (const auto& sheet : file_->getTables()) {
        if (!first)
            ImGui::SameLine(0, Theme::Spacing::XS);
        first = false;
        // one segment per call: the list of sheets is only known at run time
        int current = sheet.name == sheet_ ? 0 : -1;
        if (imshell::SegmentedTabs(sheet.name.c_str(), {sheet.name.c_str()}, &current))
            sheet_ = sheet.name; // the next frame shows it
    }
    ImGui::PopID();
}
