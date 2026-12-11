#include "utils/app_update.hpp"

#include "config.hpp"
#include "imgui.h"
#include "imshell/updater.hpp"
#include "ui/alert.hpp"
#include <atomic>
#include <mutex>
#include <thread>
#include <utility>

#ifndef DEARSQL_MOBILE
#include "cli/cli.hpp"
#endif
#ifdef _WIN32
#include <filesystem>
#include <windows.h>
#endif

namespace {

    // the portable build's check: only the manifest's version
    std::mutex gMutex;
    std::atomic_bool gForced = false;    // tests: act as the portable build
    std::function<std::string()> gFetch; // the latest version, "" on failure
    std::string gAvailable;              // a newer version, set when a check ends
    bool gChecking = false;
    bool gReport = false; // the user asked: say what the running check finds
    std::jthread gWorker;

    void openDownloadPage() {
        ImGui::GetPlatformIO().Platform_OpenInShellFn(ImGui::GetCurrentContext(),
                                                      AppUpdate::kDownloadPage);
    }

    void tellAvailable(const std::string& version) {
        Alert::show("Update Available",
                    "DearSQL " + version +
                        " is out. Download the new portable exe and use it in place of this one.",
                    {{"Download", openDownloadPage},
                     {"Later", nullptr, imshell::AlertButton::Style::Cancel}});
    }

    // the outcome of a check the user asked for
    void report(bool ok, const std::string& found) {
        if (!ok)
            return Alert::show("Update Check Failed", "Could not check for updates. Please check "
                                                      "your connection and try again.");
        if (!found.empty())
            return tellAvailable(found);
        Alert::show("Up to Date",
                    std::string("You're running the latest version (") + APP_VERSION + ").");
    }

    // called with gMutex held
    void startCheck() {
        if (gChecking)
            return;
        gChecking = true;
        if (gWorker.joinable())
            gWorker.detach(); // the previous check has ended
        gWorker = std::jthread([fetch = gFetch] {
            std::string latest = fetch ? fetch() : "";
            std::unique_lock lock(gMutex);
            gChecking = false;
            if (!latest.empty())
                gAvailable = isNewerVersion(latest, APP_VERSION) ? latest : "";
            if (!std::exchange(gReport, false))
                return;
            std::string found = gAvailable;
            lock.unlock(); // never hold it across an alert
            report(!latest.empty(), found);
        });
    }

} // namespace

namespace AppUpdate {

    bool portable() {
        if (gForced)
            return true;
#ifdef _WIN32
        static const bool value = [] {
            std::wstring path(MAX_PATH, L'\0');
            path.resize(GetModuleFileNameW(nullptr, path.data(), static_cast<DWORD>(path.size())));
            std::error_code ec;
            return !std::filesystem::exists(
                std::filesystem::path(path).parent_path() / L"WinSparkle.dll", ec);
        }();
        return value;
#else
        return false;
#endif
    }

    void forcePortableForTests(std::function<std::string()> fetch) {
        std::lock_guard lock(gMutex);
        gForced = true;
        gFetch = std::move(fetch);
        gAvailable.clear();
        gReport = false;
    }

    void start() {
        if (portable()) {
            // winsparkle would run the setup exe, which installs a second copy instead
            std::lock_guard lock(gMutex);
#ifndef DEARSQL_MOBILE
            if (!gFetch)
                gFetch = latestReleaseVersion;
#endif
            return startCheck();
        }
        // dearsql.dev publishes the appcast (macos, windows) and the manifest (linux, freebsd)
        imshell::updater::Start({.appName = "DearSQL",
                                 .version = APP_VERSION,
                                 .appcastUrl = "https://dearsql.dev/appcast.xml",
                                 .publicKey = SPARKLE_ED_PUBLIC_KEY,
                                 .manifestUrl = "https://dearsql.dev/api/version.json",
#ifdef __FreeBSD__ // the pkg: only noticed, dearsql upgrade installs it (title_bar.cpp)
                                 .assetKey = "freebsd-amd64",
#endif
                                 // windows: the inno installer stages into install\ (DearSQL.iss)
                                 .stageArguments = "/verysilent /update=true"});
    }

    std::string available() {
        if (portable()) {
            std::lock_guard lock(gMutex);
            return gAvailable;
        }
        return imshell::updater::Available() ? imshell::updater::LatestVersion() : "";
    }

    void check() {
        if (!portable())
            return imshell::updater::Check();
        std::unique_lock lock(gMutex);
        if (!gAvailable.empty()) {
            std::string found = gAvailable;
            lock.unlock();
            return tellAvailable(found);
        }
        // ask again (a release may be out since): the check reports when it ends
        gReport = true;
        startCheck();
    }

    void stop() {
        if (!portable())
            return imshell::updater::Stop();
        std::lock_guard lock(gMutex);
        if (gWorker.joinable())
            gWorker.detach(); // an http request can't be cancelled; it ends with the process
    }

} // namespace AppUpdate
