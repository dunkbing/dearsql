#include "cli/tool_args.hpp"
#include "mcp/db_tools.hpp"
#include <filesystem>
#include <fstream>
#include <gtest/gtest.h>

namespace {
    nlohmann::json tool(const std::string& command) {
        const std::string name = cli::toolName(command);
        for (const auto& t : mcp::Server::tools(true, false, true))
            if (t["name"] == name)
                return t;
        ADD_FAILURE() << "no tool " << name;
        return {};
    }

    cli::ParsedArgs parse(const std::string& command, std::vector<std::string> args) {
        return cli::parseToolArgs(tool(command), command, args);
    }
} // namespace

TEST(CliArgs, UnknownCommandsSuggestAndNeverReachTheGui) {
    EXPECT_NE(cli::unknownCommandError("serach").find("did you mean search?"), std::string::npos);
    EXPECT_NE(cli::unknownCommandError("nonsense").find("unknown command or file 'nonsense'"),
              std::string::npos);
    // commands, flags and existing files are not errors: the last two go to the GUI
    // a url in place of a command is refused without printing its password
    const auto url = cli::unknownCommandError("postgres://me:s3cret@db.example/app");
    EXPECT_NE(url.find("goes after a command"), std::string::npos);
    EXPECT_EQ(url.find("s3cret"), std::string::npos);
    EXPECT_EQ(cli::unknownCommandError("query"), "");
    EXPECT_EQ(cli::unknownCommandError("explain"), "");
    EXPECT_EQ(cli::unknownCommandError("run-query"), "");
    EXPECT_EQ(cli::unknownCommandError("upgrade"), "");
    EXPECT_EQ(cli::unknownCommandError("-psn_0_12345"), "");
    const auto file = std::filesystem::temp_directory_path() / "dearsql_cli_args_test.sqlite";
    std::ofstream(file) << "";
    EXPECT_EQ(cli::unknownCommandError(file.string()), "");
    std::filesystem::remove(file);
    EXPECT_NE(cli::unknownCommandError(file.string()), "");
}

TEST(CliArgs, UnknownOptionsSuggestTheClosest) {
    auto p = parse("query", {"--max-row", "5", "select 1"});
    EXPECT_NE(p.error.find("unknown option --max-row; did you mean --max-rows?"), std::string::npos);
    // --json used to swallow the positional after it
    p = parse("search", {"--json", "users"});
    EXPECT_NE(p.error.find("unknown option --json"), std::string::npos);
    p = parse("query", {"--bogus=1", "select 1"});
    EXPECT_NE(p.error.find("unknown option --bogus "), std::string::npos);
}

TEST(CliArgs, ValuesPositionalsAndShortFlags) {
    auto p = parse("query", {"-c", "shop.sqlite", "--max-rows=1", "select 1", "-d", "main"});
    ASSERT_EQ(p.error, "");
    EXPECT_EQ(p.args["connection"], "shop.sqlite");
    EXPECT_EQ(p.args["database"], "main");
    EXPECT_EQ(p.args["maxRows"], "1");
    EXPECT_EQ(p.args["sql"], "select 1");
    EXPECT_NE(parse("query", {"select 1", "select 2"}).error.find("unexpected argument"),
              std::string::npos);
    const auto extra = parse("query", {"select 1", "postgres://me:s3cret@db/app"}).error;
    EXPECT_NE(extra.find("use -c"), std::string::npos);
    EXPECT_EQ(extra.find("s3cret"), std::string::npos);
    EXPECT_NE(parse("query", {"--cursor"}).error.find("--cursor needs a value"), std::string::npos);
    EXPECT_TRUE(parse("query", {"--help"}).help);
    // the old spelling of the connection to open
    EXPECT_EQ(parse("connect", {"--name", "prod"}).args["connection"], "prod");
}

TEST(CliArgs, BooleansNeedNoValue) {
    // a bare boolean does not eat the positional after it
    auto p = parse("explain", {"--analyze", "select 1"});
    ASSERT_EQ(p.error, "");
    EXPECT_EQ(p.args["analyze"], "true");
    EXPECT_EQ(p.args["sql"], "select 1");
    p = parse("explain", {"select 1", "--analyze", "false"});
    EXPECT_EQ(p.args["analyze"], "false");
    EXPECT_EQ(p.args["sql"], "select 1");
    p = parse("export", {"/tmp/x.xlsx", "select 1", "--overwrite"});
    EXPECT_EQ(p.args["overwrite"], "true");
    EXPECT_EQ(p.args["path"], "/tmp/x.xlsx");
    EXPECT_EQ(parse("explain", {"--analyze=true", "select 1"}).args["analyze"], "true");
}
