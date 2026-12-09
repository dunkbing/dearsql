#pragma once

#include <nlohmann/json_fwd.hpp>
#include <optional>
#include <string>

// the `dearsql` shell command: a symlink on PATH to this executable, so
// `dearsql`, `dearsql --tui` and `dearsql --mcp` work from a terminal
namespace CliCommand {

    // the app can install it itself (macOS, Linux); Windows' installer owns PATH
    bool supported();
    // this executable, resolved: the AppImage itself on Linux; "" on Windows
    std::string executable();
    // /usr/local/bin/dearsql on macOS, ~/.local/bin/dearsql on Linux, or $DEARSQL_CLI_LINK
    std::string linkPath();
    // the link exists and points at this executable
    bool installed();
    // creates (or repoints) the link, asking for an admin password on macOS when
    // /usr/local/bin is not writable. "" on success, else the error
    std::string install();

    // a release asset in the update manifest: its path on github.com and its sha256
    struct Asset {
        std::string path;
        std::string sha256;
    };
    // downloads[key] of /api/version.json, only if its url is on https://github.com/ and its
    // sha256 is 64 lowercase hex digits (what `sha256 -q` prints); else nullopt
    std::optional<Asset> releaseAsset(const nlohmann::json& manifest, const std::string& key);

} // namespace CliCommand
