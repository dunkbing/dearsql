#include "ui/tab/workbook_tab.hpp"
#include "application.hpp"
#include "database/file_database.hpp"
#include "imgui.h"
#include "imshell/button.hpp"
#include "imshell/frames.hpp"
#include "themes.hpp"
#include "ui/tab/session_node.hpp"
#include "ui/tab/table_viewer_tab.hpp"
#include <nlohmann/json.hpp>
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
        pendingView_.reset(); // its sheet is gone
    }
    auto& viewer = viewers_[sheet_];
    if (!viewer) {
        viewer = std::make_shared<TableViewerTab>(sheet_, file_->getFullPath() + "." + sheet_, *it,
                                                  file_);
        viewer->setViewSwitcher([this](float width) { renderSheetBar(width); });
        if (pendingView_) {
            viewer->restoreView(*pendingView_);
            pendingView_.reset();
        }
    }
    // outside the sheet's id: the bar is one window for every sheet
    sheetBarId_ = ImGui::GetID("##sheet_bar");
    // per sheet, so the grids don't share scroll and column state
    ImGui::PushID(sheet_.c_str());
    viewer->render();
    ImGui::PopID();

    // the sheet viewers are not the tab manager's: their changes are saved as this tab's
    if (viewer.get() != seenViewer_ || viewer->sessionRevision() != seenRevision_) {
        seenViewer_ = viewer.get();
        seenRevision_ = viewer->sessionRevision();
        touchSession();
    }
}

void WorkbookTab::showSheet(const std::string& name) {
    if (name == sheet_)
        return;
    sheet_ = name;
    scrollToSheet_ = true;
    touchSession();
}

TableViewerTab* WorkbookTab::viewer() const {
    const auto it = viewers_.find(sheet_);
    return it != viewers_.end() ? it->second.get() : nullptr;
}

std::optional<SavedTab> WorkbookTab::sessionState() const {
    SavedTab t;
    if (pendingView_) {
        t = *pendingView_; // not shown since the restore
    } else if (const auto* shown = viewer()) {
        if (auto v = shown->sessionState())
            t = *v;
    }
    describeSessionNode(file_, t);
    t.kind = static_cast<int>(TabType::WORKBOOK);
    t.name = getName();
    if (t.state.empty())
        t.state = nlohmann::json{{"table", sheet_}}.dump();
    return t;
}

void WorkbookTab::restoreView(const SavedTab& saved) {
    const auto state = nlohmann::json::parse(saved.state, nullptr, false);
    if (!state.is_object())
        return;
    showSheet(state.value("table", ""));
    pendingView_ = saved;
}

void WorkbookTab::renderSheetBar(const float width) {
    const auto& sheets = file_->getTables();
    const auto& style = ImGui::GetStyle();
    // measured again only when the sheets or the font change, not every frame
    const BarKey key{sheets.data(), sheets.size(), ImGui::GetFontSize(), style.FramePadding.x};
    if (key != barKey_) {
        barKey_ = key;
        barWidth_ = 0;
        for (const auto& sheet : sheets)
            barWidth_ += ImGui::CalcTextSize(sheet.name.c_str()).x + style.FramePadding.x * 2 +
                         Theme::Spacing::XS;
    }
    const float content = barWidth_;
    // only as wide as the sheets, up to what paging leaves; the rest scrolls, without a bar
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0, 0));
    ImGui::BeginChild(sheetBarId_, ImVec2(std::min(width, content), ImGui::GetFrameHeight()),
                      ImGuiChildFlags_None,
                      ImGuiWindowFlags_HorizontalScrollbar | ImGuiWindowFlags_NoScrollbar);
    // a plain wheel scrolls it sideways too (a trackpad already does)
    if (const float wheel = ImGui::GetIO().MouseWheel;
        wheel != 0 && ImGui::IsWindowHovered() && !ImGui::GetIO().KeyShift)
        ImGui::SetScrollX(ImGui::GetScrollX() - wheel * ImGui::GetFontSize() * 3);
    bool first = true;
    for (const auto& sheet : sheets) {
        if (!first)
            ImGui::SameLine(0, Theme::Spacing::XS);
        first = false;
        // one segment per call: the list of sheets is only known at run time
        int current = sheet.name == sheet_ ? 0 : -1;
        if (imshell::SegmentedTabs(sheet.name.c_str(), {sheet.name.c_str()}, &current))
            showSheet(sheet.name); // the next frame shows it
        if (current == 0 && scrollToSheet_) {
            ImGui::SetScrollHereX(0.5f);
            scrollToSheet_ = false;
        }
    }
    ImGui::EndChild();
    ImGui::PopStyleVar();
}
