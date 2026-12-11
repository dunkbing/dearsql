#pragma once

#include <functional>
#include <string>

// update checks: imshell's updater, except in the portable windows exe, which has no
// installer to update through and only notices a release (the download page has the new exe)
namespace AppUpdate {

    inline constexpr const char* kDownloadPage = "https://dearsql.dev/#downloads";

    // windows: no WinSparkle.dll next to the exe (delay-loaded; only the installer ships it)
    bool portable();
    // once, after the window exists: the silent background check
    void start();
    // a newer release to show in the title bar, "" if none (macos and the installed windows
    // build prompt by themselves)
    std::string available();
    // the user asked (Settings)
    void check();
    // tests: act as the portable build, with fetch (the latest version, "" on failure) in place
    // of the request to dearsql.dev
    void forcePortableForTests(std::function<std::string()> fetch);
    // before exit
    void stop();

} // namespace AppUpdate
