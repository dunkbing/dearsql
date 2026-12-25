#pragma once

// `dearsql <command> [args] [--flag value]`: command names and argument parsing
// for the MCP tools as one-shot commands. pure (no I/O), so it is unit-tested

#include <nlohmann/json.hpp>
#include <string>
#include <vector>

namespace cli {

    // short name or kebab case to the tool name: "query" -> "run_query"
    std::string toolName(std::string name);
    // the short name of a tool, or "" when it has none
    std::string shortName(const std::string& tool);
    bool isToolCommand(const std::string& arg);
    // maxRows -> max-rows
    std::string kebab(const std::string& prop);

    // the error for a first argument that is no command, flag or existing file
    // (the GUI only opens files), or "" when it is one of those
    std::string unknownCommandError(const std::string& first);

    struct ParsedArgs {
        nlohmann::json args = nlohmann::json::object();
        bool help = false;
        std::string error; // a usage error: exit 2
    };
    // flags and positionals against the tool's inputSchema; command is what the user typed
    ParsedArgs parseToolArgs(const nlohmann::json& tool, const std::string& command,
                             const std::vector<std::string>& args);

} // namespace cli
