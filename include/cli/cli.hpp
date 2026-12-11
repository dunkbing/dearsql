#pragma once

#include <optional>

// `dearsql --tui` / `--mcp` / `--help`; nullopt when argv is for the GUI
std::optional<int> runCli(int argc, char** argv);

#include <string>

// the newest release's version in dearsql.dev's update manifest; "" when the check fails
std::string latestReleaseVersion();
// dotted versions: 0.7.10 is newer than 0.7.9
bool isNewerVersion(const std::string& a, const std::string& b);
