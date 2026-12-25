#include "cli/tool_args.hpp"

#include "mcp/db_tools.hpp"
#include "mcp/fuzzy.hpp"
#include <algorithm>
#include <cctype>
#include <filesystem>
#include <map>
#include <optional>

namespace cli {

    namespace {
        // short names; the full tool names (snake or kebab case) work too
        const std::map<std::string, std::string> ALIASES = {
            {"connections", "list_connections"}, {"tables", "list_tables"}, {"search", "search_schema"},
            {"describe", "describe_table"},      {"query", "run_query"},    {"exec", "execute_sql"},
            {"export", "export_query"},          {"explain", "explain_query"},
            {"profile", "profile_table"},        {"diff", "diff_schema"}};

        // max-rows -> maxRows
        std::string camel(const std::string& flag) {
            std::string out;
            for (size_t i = 0; i < flag.size(); ++i)
                out += flag[i] == '-' && i + 1 < flag.size() ? (char)std::toupper(flag[++i]) : flag[i];
            return out;
        }

        // "; did you mean <x>?" for the closest candidate, or ""
        std::string didYouMean(const std::string& input, const std::vector<std::string>& candidates,
                               const std::string& prefix = "") {
            int best = 0;
            std::string pick;
            for (const auto& c : candidates)
                if (int s = fuzzy::score(input, c); s > best) {
                    best = s;
                    pick = c;
                }
            return pick.empty() ? "" : "; did you mean " + prefix + pick + "?";
        }
    } // namespace

    std::string toolName(std::string name) {
        std::ranges::replace(name, '-', '_');
        auto it = ALIASES.find(name);
        return it == ALIASES.end() ? name : it->second;
    }

    std::string shortName(const std::string& tool) {
        for (const auto& [alias, full] : ALIASES)
            if (full == tool)
                return alias;
        return "";
    }

    bool isToolCommand(const std::string& arg) {
        const std::string name = toolName(arg);
        return name == "tools" || std::ranges::any_of(mcp::Server::tools(true, false, true),
                                                      [&](auto& t) { return t["name"] == name; });
    }

    std::string kebab(const std::string& prop) {
        std::string flag;
        for (char c : prop)
            flag += std::isupper(static_cast<unsigned char>(c))
                        ? std::string("-") + (char)std::tolower(c)
                        : std::string(1, c);
        return flag;
    }

    std::string unknownCommandError(const std::string& first) {
        // a mistyped command must not open the GUI: an agent's shell would hang on it.
        // the GUI only takes a file, and the OS passes it existing paths
        std::error_code ec;
        if (first.starts_with('-') || first == "upgrade" || isToolCommand(first) ||
            std::filesystem::exists(first, ec))
            return "";
        // never echo a url: it may carry a password
        if (first.find("://") != std::string::npos)
            return "dearsql: a connection URL goes after a command, e.g. dearsql query -c <url> "
                   "\"SELECT 1\" (dearsql tools lists the commands)";
        std::vector<std::string> names = {"tools", "upgrade"};
        for (const auto& [alias, _] : ALIASES)
            names.push_back(alias);
        for (const auto& t : mcp::Server::tools(true, false, true))
            names.push_back(t["name"]);
        return "dearsql: unknown command or file '" + first + "'" + didYouMean(first, names) +
               " (dearsql tools lists the commands; dearsql --help the rest)";
    }

    ParsedArgs parseToolArgs(const nlohmann::json& tool, const std::string& command,
                             const std::vector<std::string>& args) {
        ParsedArgs out;
        const std::string name = tool["name"];
        const auto& props = tool["inputSchema"]["properties"];
        const auto required = tool["inputSchema"].value("required", nlohmann::json::array());
        size_t nextPositional = 0;
        for (size_t i = 0; i < args.size(); ++i) {
            const std::string& a = args[i];
            if (a == "-h" || a == "--help") {
                out.help = true;
                return out;
            }
            if (a.size() > 1 && a[0] == '-' && a != "-") {
                std::string key = a.substr(a.find_first_not_of('-'));
                std::optional<std::string> value;
                if (auto eq = key.find('='); eq != std::string::npos) {
                    value = key.substr(eq + 1);
                    key = key.substr(0, eq);
                }
                key = key == "c" ? "connection" : key == "d" ? "database" : camel(key);
                // `connect --name x` named the connection to open before --save-as existed
                if (!props.contains(key) && !(name == "connect" && key == "name")) {
                    std::vector<std::string> flags;
                    for (const auto& [prop, _] : props.items())
                        flags.push_back(kebab(prop));
                    out.error = "dearsql: unknown option " + a.substr(0, a.find('=')) +
                                didYouMean(kebab(key), flags, "--") + " (see dearsql " + command +
                                " --help)";
                    return out;
                }
                const bool boolean = props.contains(key) && props[key].value("type", "") == "boolean";
                if (!value && boolean) {
                    // a bare --analyze is on; an explicit true/false after it is its value
                    value = i + 1 < args.size() && (args[i + 1] == "true" || args[i + 1] == "false")
                                ? args[++i]
                                : "true";
                } else if (!value && i + 1 < args.size()) {
                    value = args[++i];
                } else if (!value) {
                    out.error = "dearsql: " + a + " needs a value";
                    return out;
                }
                out.args[key] = *value;
            } else if (nextPositional < required.size()) {
                out.args[required[nextPositional++].get<std::string>()] = a;
            } else {
                // never echo a url: it may carry a password
                const std::string shown =
                    a.find("://") == std::string::npos ? "'" + a + "'" : "(a URL; use -c)";
                out.error =
                    "dearsql: unexpected argument " + shown + "; see dearsql " + command + " --help";
                return out;
            }
        }
        if (name == "connect" && !out.args.contains("connection") && out.args.contains("name")) {
            out.args["connection"] = out.args["name"];
            out.args.erase("name");
        }
        return out;
    }

} // namespace cli
