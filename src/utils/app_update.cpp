#include "utils/app_update.hpp"

#include "config.hpp"
#include "imgui.h"
#include "imshell/updater.hpp"
#include "ui/alert.hpp"

#ifdef _WIN32
#include "cli/cli.hpp"
#include <atomic>
#include <filesystem>
#include <mutex>
#include <thread>
#include <windows.h>
#endif

namespace {

    void openDownloadPage() {
        ImGui::GetPlatformIO().Platform_OpenInShellFn(ImGui::GetCurrentContext(),
                                                      AppUpdate::kDownloadPage);
    }

#ifdef _WIN32
    // the portable build's check: only the manifest's version
    std::mutex gMutex;
    std::string gLatest; // "" until a check succeeds
    std::atomic_bool gChecking = false;
    std::jthread gWorker;

    void startCheck() {
        if (gChecking.exchange(true))
            return;
        gWorker = std::jthread([] {
            if (auto latest = latestReleaseVersion(); !latest.empty()) {
                std::lock_guard lock(gMutex);
                gLatest = std::move(latest);
            }
            gChecking = false;
        });
    }
#endif

} // namespace

namespace AppUpdate {

    bool portable() {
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

    void start() {
#ifdef _WIN32
        // winsparkle would run the setup exe, which installs a second copy instead
        if (portable())
            return startCheck();
#endif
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
#ifdef _WIN32
        if (portable()) {
            std::lock_guard lock(gMutex);
            return !gLatest.empty() && isNewerVersion(gLatest, APP_VERSION) ? gLatest : "";
        }
#endif
        return imshell::updater::Available() ? imshell::updater::LatestVersion() : "";
    }

    void check() {
#ifdef _WIN32
        if (portable()) {
            if (const auto latest = available(); !latest.empty()) {
                openDownloadPage();
                return Alert::show("Update Available",
                                   "DearSQL " + latest +
                                       " is out. Download the new portable exe from the page "
                                       "that just opened and use it in place of this one.");
            }
            bool known;
            {
                std::lock_guard lock(gMutex);
                known = !gLatest.empty();
            }
            startCheck(); // for the next time
            if (known)
                return Alert::show("Up to Date",
                                   std::string("You're running the latest version (") +
                                       APP_VERSION + ").");
            return Alert::show("Update Check Failed",
                               "Could not check for updates. Please check your connection and "
                               "try again.");
        }
#endif
        imshell::updater::Check();
    }

    void stop() {
#ifdef _WIN32
        if (portable()) {
            if (gWorker.joinable())
                gWorker.detach(); // an http request can't be cancelled; it ends with the process
            return;
        }
#endif
        imshell::updater::Stop();
    }

} // namespace AppUpdate
