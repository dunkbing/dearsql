#include "mcp/db_tools.hpp"
#include "mcp/fuzzy.hpp"
#include <OpenXLSX.hpp>
#include <dearsql/factory.hpp>
#include <filesystem>
#include <gtest/gtest.h>
#include <map>

namespace {

    class OneConnectionHost : public mcp::Host {
    public:
        explicit OneConnectionHost(std::shared_ptr<dearsql::IConnection> conn)
            : conn_(std::move(conn)) {}
        std::vector<mcp::ConnectionEntry> connections() override {
            return {{"shop", "sqlite", true}};
        }
        std::string connect(const std::string&) override {
            return "";
        }
        std::shared_ptr<dearsql::IConnection> connection(const std::string& name) override {
            return name == "shop" ? conn_ : nullptr;
        }

    private:
        std::shared_ptr<dearsql::IConnection> conn_;
    };

    class McpToolsTest : public ::testing::Test {
    protected:
        void SetUp() override {
            dearsql::ConnectionInfo info;
            info.type = dearsql::DatabaseType::SQLITE;
            info.path = ":memory:";
            info.name = "shop";
            conn = dearsql::makeConnection(info);
            ASSERT_TRUE(conn->open().first);
            auto r = conn->database()->execute(
                "CREATE TABLE users (id INTEGER PRIMARY KEY, email TEXT NOT NULL, created_at TEXT);"
                "CREATE TABLE orders (id INTEGER PRIMARY KEY, user_id INTEGER REFERENCES "
                "users(id), "
                "total REAL);"
                "WITH RECURSIVE n(i) AS (SELECT 1 UNION ALL SELECT i + 1 FROM n WHERE i < 120) "
                "INSERT INTO users (email) SELECT 'u' || i || '@x.io' FROM n;",
                0);
            ASSERT_TRUE(r.success()) << r.errorMessage();
            host = std::make_unique<OneConnectionHost>(conn);
            server = std::make_unique<mcp::Server>(*host);
        }

        std::pair<std::string, bool> call(const std::string& tool, nlohmann::json args) {
            auto r = server->callTool(tool, args);
            return {r["content"][0]["text"].get<std::string>(), r["isError"].get<bool>()};
        }

        static std::string cursorIn(const std::string& text) {
            const auto pos = text.rfind("cursor: ");
            return pos == std::string::npos ? ""
                                            : text.substr(pos + 8, text.find('\n', pos) - pos - 8);
        }

        std::shared_ptr<dearsql::IConnection> conn;
        std::unique_ptr<OneConnectionHost> host;
        std::unique_ptr<mcp::Server> server;
    };

} // namespace

TEST(Fuzzy, RanksExactPrefixSubstringTypo) {
    EXPECT_EQ(fuzzy::score("user_id", "userId"), 1000);
    EXPECT_GT(fuzzy::score("user", "users"), fuzzy::score("user", "power_users"));
    EXPECT_GT(fuzzy::score("usres", "users"), 0); // typo
    EXPECT_EQ(fuzzy::score("invoice", "orders"), 0);
}

TEST_F(McpToolsTest, SearchFindsColumnsAcrossTablesWithTypos) {
    auto [text, err] = call("search_schema", {{"query", "ordr usr"}});
    ASSERT_FALSE(err) << text;
    EXPECT_NE(text.find("column orders.user_id"), std::string::npos) << text;

    auto [best, err2] = call("search_schema", {{"query", "users"}});
    EXPECT_NE(best.find("→ describe_table users"), std::string::npos) << best;
}

TEST_F(McpToolsTest, DescribeShowsKeysAndResolvesNearMisses) {
    auto [text, err] = call("describe_table", {{"table", "order"}});
    ASSERT_FALSE(err) << text;
    EXPECT_NE(text.find("closest match orders"), std::string::npos) << text;
    EXPECT_NE(text.find("→ users(id)"), std::string::npos) << text;

    auto [users, err2] = call("describe_table", {{"name", "users"}});
    EXPECT_NE(users.find("referenced by: orders(user_id)"), std::string::npos) << users;
}

// #110: long values are cut by default, with a hint; maxCellChars 0 returns them whole,
// even past the page's byte limit
TEST_F(McpToolsTest, LongValuesReadWhole) {
    const std::string sql = "SELECT printf('%.100000c', 'x') AS big";
    auto [cut, err] = call("run_query", {{"sql", sql}});
    ASSERT_FALSE(err) << cut;
    EXPECT_NE(cut.find("…(+99800 chars)"), std::string::npos) << cut.substr(0, 400);
    EXPECT_NE(cut.find("maxCellChars"), std::string::npos);

    auto [whole, err2] = call("run_query", {{"sql", sql}, {"maxCellChars", 0}});
    ASSERT_FALSE(err2) << whole.substr(0, 400);
    EXPECT_NE(whole.find(std::string(100000, 'x')), std::string::npos);
    EXPECT_EQ(whole.find("maxCellChars"), std::string::npos);

    // escapes (a newline shows as \n) do not count toward the limit
    auto [lines, err3] =
        call("run_query", {{"sql", "SELECT 'a' || char(10) || 'bc' AS v"}, {"maxCellChars", 0}});
    ASSERT_FALSE(err3) << lines;
    EXPECT_NE(lines.find("a\\nbc\n"), std::string::npos) << lines;
    EXPECT_EQ(lines.find("chars)"), std::string::npos) << lines;
}

TEST_F(McpToolsTest, QueryPagesThroughCursor) {
    auto [first, err] = call("run_query", {{"sql", "SELECT id, email FROM users ORDER BY id"},
                                           {"maxRows", "50"}}); // numbers may arrive as strings
    ASSERT_FALSE(err) << first;
    EXPECT_NE(first.find("rows 1-50 of 120"), std::string::npos) << first;
    const auto pos = first.find("cursor: ");
    ASSERT_NE(pos, std::string::npos);
    const std::string cursor = cursorIn(first);

    auto [second, err2] = call("run_query", {{"cursor", cursor}, {"maxRows", 100}});
    EXPECT_NE(second.find("rows 51-120 of 120"), std::string::npos) << second;
    EXPECT_EQ(second.find("cursor:"), std::string::npos);
}

TEST_F(McpToolsTest, QueryRejectsWritesAndSuggestsNames) {
    auto [write, err] = call("run_query", {{"sql", "DELETE FROM users"}});
    EXPECT_TRUE(err);
    EXPECT_NE(write.find("Rejected"), std::string::npos);

    // #134: a plain EXPLAIN of a write returns the plan and changes nothing; ANALYZE stays out
    auto [plan, explainErr] = call("run_query", {{"sql", "EXPLAIN QUERY PLAN DELETE FROM users"}});
    EXPECT_FALSE(explainErr) << plan;
    auto [analyzed, analyzeErr] = call("run_query", {{"sql", "EXPLAIN ANALYZE DELETE FROM users"}});
    EXPECT_TRUE(analyzeErr);
    auto [left, countErr] = call("run_query", {{"sql", "SELECT count(*) AS n FROM users"}});
    EXPECT_NE(left.find("120"), std::string::npos) << left; // all 120 still there

    auto [typo, err2] = call("run_query", {{"query", "SELECT * FROM user"}});
    EXPECT_TRUE(err2);
    EXPECT_NE(typo.find("Did you mean: users"), std::string::npos) << typo;

    // a column of another table: point there, never suggest the same name back
    auto [col, err3] = call("run_query", {{"sql", "SELECT user_id FROM users"}});
    EXPECT_TRUE(err3);
    EXPECT_EQ(col.find("Did you mean: user_id"), std::string::npos) << col;
    EXPECT_NE(col.find("user_id is a column of: orders"), std::string::npos) << col;
}

TEST_F(McpToolsTest, ServesJsonRpcWithInstructions) {
    auto init = server->handle({{"jsonrpc", "2.0"}, {"id", 1}, {"method", "initialize"}});
    EXPECT_NE(init["result"]["instructions"].get<std::string>().find("search_schema"),
              std::string::npos);
    auto list = server->handle({{"jsonrpc", "2.0"}, {"id", 2}, {"method", "tools/list"}});
    EXPECT_EQ(list["result"]["tools"].size(), 12u); // export_query included (desktop)
    EXPECT_TRUE(
        server->handle({{"jsonrpc", "2.0"}, {"method", "notifications/initialized"}}).is_null());
}

TEST(Fuzzy, SwapIsOneEdit) {
    EXPECT_EQ(fuzzy::editDistance("nmae", "name"), 1u);
    EXPECT_GT(fuzzy::score("nmae", "name"), 0);
}

TEST_F(McpToolsTest, CursorFromAnotherToolOrQueryIsNotReused) {
    auto [tables, err] = call("list_tables", {{"maxResults", 1}});
    ASSERT_FALSE(err) << tables;
    const auto cursor = cursorIn(tables);
    auto [wrong, err2] = call("run_query", {{"cursor", cursor}});
    EXPECT_TRUE(err2);
    EXPECT_NE(wrong.find("belongs to list_tables"), std::string::npos) << wrong;
    // new sql wins over a stale cursor
    auto [fresh, err3] = call("run_query", {{"sql", "SELECT 'other' AS q"}, {"cursor", cursor}});
    EXPECT_FALSE(err3) << fresh;
    EXPECT_NE(fresh.find("other"), std::string::npos) << fresh;
}

TEST_F(McpToolsTest, CellsEscapePipesAndShowBlobs) {
    auto [text, err] = call("run_query", {{"sql", "SELECT 'a|b' AS x, x'00ff' AS b"}});
    ASSERT_FALSE(err) << text;
    EXPECT_NE(text.find("a\\|b | 0x00FF"), std::string::npos) << text;
}

TEST_F(McpToolsTest, SearchToleratesOneBadWordAndNamesTheDatabase) {
    auto [text, err] = call("search_schema", {{"query", "usres emial"}});
    EXPECT_NE(text.find("users.email"), std::string::npos) << text;
    auto [partial, err2] = call("search_schema", {{"query", "emial zzzzqx"}});
    EXPECT_NE(partial.find("users.email"), std::string::npos) << partial;
    auto [none, err3] = call("search_schema", {{"query", "zzzzqx"}});
    EXPECT_NE(none.find("of shop"), std::string::npos) << none;
}

TEST_F(McpToolsTest, QuerySaysWhyAPageIsShortAndThatTheTotalIsCapped) {
    auto [text, err] = call("run_query", {{"sql", "WITH RECURSIVE s(n) AS (SELECT 1 UNION ALL "
                                                  "SELECT n+1 FROM s WHERE n < 3000) SELECT n, "
                                                  "printf('%0150d', n) FROM s"},
                                          {"maxRows", 500}});
    ASSERT_FALSE(err) << text;
    EXPECT_NE(text.find("1000+ (only the first 1000 are fetched)"), std::string::npos) << text;
    EXPECT_NE(text.find("page cut at"), std::string::npos) << text;
    EXPECT_NE(text.find("cursor: "), std::string::npos) << text;
}

TEST_F(McpToolsTest, ConnectToAnUnknownUrlSaysWhy) {
    auto [text, err] = call("connect", {{"name", "postgres://me@localhost/nope"}});
    EXPECT_TRUE(err);
    EXPECT_NE(text.find("add it in DearSQL"), std::string::npos) << text;
}

TEST_F(McpToolsTest, UnknownConnectionUrlHidesThePassword) {
    auto [text, err] = call("run_query", {{"connection", "postgres://me:s3cret@db.example/app"},
                                          {"sql", "SELECT 1"}});
    EXPECT_TRUE(err);
    EXPECT_EQ(text.find("s3cret"), std::string::npos) << text;
    EXPECT_NE(text.find("postgres://me:***@db.example/app"), std::string::npos) << text;
}

TEST_F(McpToolsTest, WritesOnlyWithAllowWrites) {
    auto listed = [](mcp::Server& s) {
        const auto tools =
            s.handle({{"jsonrpc", "2.0"}, {"id", 1}, {"method", "tools/list"}})["result"]["tools"];
        return std::ranges::any_of(tools, [](const auto& t) { return t["name"] == "execute_sql"; });
    };
    EXPECT_FALSE(listed(*server));
    EXPECT_TRUE(call("execute_sql", {{"sql", "DELETE FROM users"}}).second);

    mcp::Server writer(*host, true);
    EXPECT_TRUE(listed(writer));
    auto r = writer.callTool("execute_sql", {{"sql", "DELETE FROM users WHERE id <= 20"}});
    const auto text = r["content"][0]["text"].get<std::string>();
    ASSERT_FALSE(r["isError"].get<bool>()) << text;
    EXPECT_NE(text.find("20 rows affected"), std::string::npos) << text;
    r = writer.callTool("run_query", {{"sql", "DELETE FROM users"}});
    EXPECT_NE(r["content"][0]["text"].get<std::string>().find("Use execute_sql"),
              std::string::npos);
}

namespace {
    // the GUI's shape: every write is asked about, connections can be saved
    class AskingHost : public OneConnectionHost {
    public:
        using OneConnectionHost::OneConnectionHost;
        std::string answer; // "" = approve
        std::vector<std::string> asked;
        std::string approveWrite(const std::string& connection, const std::string& sql) override {
            asked.push_back(connection + ": " + sql);
            return answer;
        }
        bool canSaveConnections() override {
            return true;
        }
        std::string savedLabel; // "tag color" of the last save
        std::string saveConnection(const std::string& spec, const std::string& name, const std::string& tag,
                                   const std::string& color, std::string& error) override {
            savedLabel = tag + " " + color;
            if (spec.starts_with("postgres://"))
                return name.empty() ? "shop" : name; // pretend saved, then "shop" opens
            error = "the user rejected it";
            return "";
        }
    };

    // the user's connection beside two an agent added
    class LabelledHost : public AskingHost {
    public:
        using AskingHost::AskingHost;
        std::vector<std::string> changed;
        std::vector<mcp::ConnectionEntry> connections() override {
            return {{"shop", "sqlite", true, "prod", "red"},
                    {"scratch", "postgresql", false, "agent-docker", "purple"},
                    {"old", "postgresql", false, "agent", ""}};
        }
        std::string updateConnection(const std::string& name, const std::string& newName, const std::string& tag,
                                     const std::string& color) override {
            changed.push_back("update " + name + " " + newName + " " + tag + " " + color);
            return "";
        }
        std::string removeConnection(const std::string& name) override {
            changed.push_back("remove " + name);
            return "";
        }
    };
} // namespace

TEST_F(McpToolsTest, WritesWaitForTheUserAndAddConnectionSaves) {
    AskingHost asking(conn);
    mcp::Server s(asking, true);
    auto text = [](const nlohmann::json& r) { return r["content"][0]["text"].get<std::string>(); };

    asking.answer = "the user rejected it";
    auto r = s.callTool("execute_sql", {{"sql", "DELETE FROM users WHERE id = 1"}});
    EXPECT_TRUE(r["isError"].get<bool>());
    EXPECT_NE(text(r).find("Not run: the user rejected it"), std::string::npos) << text(r);
    ASSERT_EQ(asking.asked.size(), 1u);
    EXPECT_EQ(asking.asked[0], "shop: DELETE FROM users WHERE id = 1");

    asking.answer = "";
    r = s.callTool("execute_sql", {{"sql", "DELETE FROM users WHERE id = 1"}});
    EXPECT_NE(text(r).find("1 rows affected"), std::string::npos) << text(r);

    auto listed = s.handle({{"jsonrpc", "2.0"}, {"id", 1}, {"method", "tools/list"}}).dump();
    EXPECT_NE(listed.find("add_connection"), std::string::npos);
    r = s.callTool("add_connection", {{"url", "postgres://me@localhost/shop"}});
    EXPECT_NE(text(r).find("Saved as shop (tag agent) and connected"), std::string::npos) << text(r);
    r = s.callTool("add_connection", {{"url", "/nope.db"}});
    EXPECT_NE(text(r).find("Not saved: the user rejected it"), std::string::npos) << text(r);

    // the cli host can't save, so the tool isn't there
    listed = server->handle({{"jsonrpc", "2.0"}, {"id", 1}, {"method", "tools/list"}}).dump();
    EXPECT_EQ(listed.find("add_connection"), std::string::npos);
}

// `dearsql run_query` is one process per call: a cursor must work on a new server
TEST_F(McpToolsTest, CursorsOutliveTheServer) {
    const std::string sql = "SELECT id FROM users ORDER BY id";
    auto [first, err] = call("run_query", {{"sql", sql}, {"maxRows", 50}});
    auto [tables, err2] = call("list_tables", {{"maxResults", 1}});
    server = std::make_unique<mcp::Server>(*host);

    auto [lost, err3] = call("run_query", {{"cursor", cursorIn(first)}});
    EXPECT_TRUE(err3);
    EXPECT_NE(lost.find("with the same sql"), std::string::npos) << lost;
    auto [next, err4] = call("run_query", {{"sql", sql}, {"cursor", cursorIn(first)}});
    EXPECT_NE(next.find("rows 51-100 of 120\nid\n51\n"), std::string::npos) << next;
    auto [page2, err5] = call("list_tables", {{"cursor", cursorIn(tables)}});
    EXPECT_FALSE(err5) << page2;
    EXPECT_NE(page2.find("users"), std::string::npos) << page2;
}

// the same sql on two connections pages through each one's own rows
TEST(McpCursors, SameSqlOnTwoConnectionsKeepsItsOwnRows) {
    struct TwoHost : mcp::Host {
        std::map<std::string, std::shared_ptr<dearsql::IConnection>> conns;
        std::vector<mcp::ConnectionEntry> connections() override {
            return {{"a", "sqlite", true}, {"b", "sqlite", true}};
        }
        std::string connect(const std::string&) override {
            return "";
        }
        std::shared_ptr<dearsql::IConnection> connection(const std::string& n) override {
            return conns.contains(n) ? conns[n] : nullptr;
        }
    } host;
    for (std::string name : {"a", "b"}) {
        dearsql::ConnectionInfo info;
        info.type = dearsql::DatabaseType::SQLITE;
        info.path = ":memory:";
        info.name = name;
        auto conn = dearsql::makeConnection(info);
        ASSERT_TRUE(conn->open().first);
        conn->database()->execute("CREATE TABLE t (v TEXT); INSERT INTO t VALUES ('" + name +
                                      "1'), ('" + name + "2');",
                                  0);
        host.conns[name] = conn;
    }
    mcp::Server server(host);
    auto text = [&](nlohmann::json args) {
        return server.callTool("run_query", args)["content"][0]["text"].get<std::string>();
    };
    const std::string sql = "SELECT v FROM t ORDER BY v";
    const auto a = text({{"connection", "a"}, {"sql", sql}, {"maxRows", 1}});
    text({{"connection", "b"}, {"sql", sql}, {"maxRows", 1}});
    const auto cursor = a.substr(a.rfind("cursor: ") + 8,
                                 a.find('\n', a.rfind("cursor: ")) - a.rfind("cursor: ") - 8);
    EXPECT_NE(text({{"cursor", cursor}}).find("a2"), std::string::npos);
    EXPECT_NE(text({{"connection", "a"}, {"sql", sql}, {"cursor", cursor}}).find("a2"),
              std::string::npos);
    // a's cursor with b named: b's query from the start
    EXPECT_NE(text({{"connection", "b"}, {"sql", sql}, {"cursor", cursor}}).find("b1"),
              std::string::npos);
}

TEST_F(McpToolsTest, ExplainShowsThePlanAndWarnsAboutRepeatedScans) {
    // neither side has an index on the join columns
    auto [text, err] =
        call("explain_query",
             {{"sql", "SELECT * FROM users u JOIN orders o ON o.total = u.created_at"}});
    EXPECT_FALSE(err) << text;
    EXPECT_NE(text.find("SCAN"), std::string::npos) << text;
    EXPECT_NE(text.find("Warnings"), std::string::npos) << text;

    auto [quiet, err2] = call("explain_query", {{"sql", "SELECT * FROM users WHERE id = 3"}});
    EXPECT_NE(quiet.find("No warnings"), std::string::npos) << quiet;

    auto [refused, isErr] =
        call("explain_query", {{"sql", "DELETE FROM users"}, {"analyze", true}});
    EXPECT_TRUE(isErr) << refused;
}

TEST_F(McpToolsTest, ReviewIndexesFindsTheUnindexedForeignKeyAndExplainsIt) {
    auto [text, err] = call("review_indexes", nlohmann::json::object());
    EXPECT_FALSE(err) << text;
    EXPECT_NE(text.find("[unindexed-fk] orders (user_id) references users"), std::string::npos)
        << text;
    EXPECT_NE(text.find("CREATE INDEX idx_orders_user_id ON orders (user_id);"), std::string::npos)
        << text;
    auto [doc, docErr] = call("explain_finding", {{"code", "unindexed-fk"}});
    EXPECT_FALSE(docErr);
    EXPECT_NE(doc.find("How to confirm:"), std::string::npos) << doc;
    EXPECT_TRUE(call("explain_finding", {{"code", "bogus"}}).second);
    auto [one, oneErr] = call("review_indexes", {{"table", "users"}});
    EXPECT_NE(one.find("No index findings in 1 table."), std::string::npos) << one;
}

TEST_F(McpToolsTest, PromptsListAndFillTheirArguments) {
    auto list = server->handle({{"jsonrpc", "2.0"}, {"id", 1}, {"method", "prompts/list"}});
    ASSERT_EQ(list["result"]["prompts"].size(), 2u);
    auto got = server->handle({{"jsonrpc", "2.0"},
                               {"id", 2},
                               {"method", "prompts/get"},
                               {"params",
                                {{"name", "diagnose-slow-query"},
                                 {"arguments", {{"sql", "SELECT '{sql}' FROM orders"}}}}}});
    const std::string text = got["result"]["messages"][0]["content"]["text"];
    EXPECT_NE(text.find("SELECT '{sql}' FROM orders"), std::string::npos) << text;
    EXPECT_NE(text.find("connection (not given)"), std::string::npos) << text;
    auto bad = server->handle(
        {{"jsonrpc", "2.0"}, {"id", 3}, {"method", "prompts/get"}, {"params", {{"name", "x"}}}});
    EXPECT_TRUE(bad.contains("error"));
}

TEST_F(McpToolsTest, ExplainRefusesASecondStatement) {
    // EXPLAIN covers only the first statement: the DROP would run
    auto [text, err] = call("explain_query", {{"sql", "SELECT 1; DROP TABLE orders"}});
    EXPECT_TRUE(err) << text;
    auto [text3, err3] =
        call("explain_query", {{"sql", "SELECT 1; /*!50000 DROP TABLE orders */"}});
    EXPECT_TRUE(err3) << text3;
    auto [rows, err2] = call("run_query", {{"sql", "SELECT COUNT(*) FROM orders"}});
    EXPECT_FALSE(err2) << rows;
}

TEST_F(McpToolsTest, ProfileShowsNullsDistinctAndCommonValues) {
    ASSERT_TRUE(
        conn->database()
            ->execute("INSERT INTO orders (user_id, total) VALUES (1, 5), (1, 5), (2, 7);", 0)
            .success());
    auto [text, err] = call("profile_table", {{"table", "orders"}});
    ASSERT_FALSE(err) << text;
    EXPECT_NE(text.find("orders: 3 rows."), std::string::npos) << text;
    EXPECT_NE(text.find("- total REAL: 0% null, 2 distinct, 5.0 .. 7.0; top: 5.0 (2), 7.0 (1)"),
              std::string::npos)
        << text;
    auto [users, err2] = call("profile_table", {{"table", "users"}, {"sample", 100}});
    EXPECT_NE(users.find("first 100 rows (not a random sample"), std::string::npos) << users;
    EXPECT_NE(users.find("- created_at TEXT: 100% null"), std::string::npos) << users;
}

namespace {
    class TwoConnectionHost : public mcp::Host {
    public:
        std::map<std::string, std::shared_ptr<dearsql::IConnection>> conns;
        std::vector<mcp::ConnectionEntry> connections() override {
            std::vector<mcp::ConnectionEntry> out;
            for (const auto& [name, c] : conns)
                out.push_back({name, "sqlite", true});
            return out;
        }
        std::string connect(const std::string&) override {
            return "";
        }
        std::shared_ptr<dearsql::IConnection> connection(const std::string& name) override {
            return conns.contains(name) ? conns[name] : nullptr;
        }
    };
} // namespace

TEST_F(McpToolsTest, DiffSchemaListsWhatWouldMakeOneMatchTheOther) {
    dearsql::ConnectionInfo info;
    info.type = dearsql::DatabaseType::SQLITE;
    info.path = ":memory:";
    auto dev = dearsql::makeConnection(info);
    ASSERT_TRUE(dev->open().first);
    ASSERT_TRUE(dev->database()
                    ->execute("CREATE TABLE users (id INTEGER PRIMARY KEY, email TEXT NOT NULL, "
                              "created_at TEXT, name TEXT);"
                              "CREATE INDEX idx_users_email ON users (email);",
                              0)
                    .success());
    TwoConnectionHost two;
    two.conns = {{"shop", conn}, {"dev", dev}};
    mcp::Server s(two);
    auto r = s.callTool("diff_schema", {{"connection", "shop"}, {"otherConnection", "dev"}});
    const std::string text = r["content"][0]["text"];
    ASSERT_FALSE(r["isError"].get<bool>()) << text;
    EXPECT_NE(text.find("ALTER TABLE \"users\" ADD COLUMN \"name\" TEXT;"), std::string::npos)
        << text;
    EXPECT_NE(text.find("CREATE INDEX \"idx_users_email\" ON \"users\" (\"email\");"),
              std::string::npos)
        << text;
    EXPECT_NE(text.find("DROP TABLE \"orders\";"), std::string::npos) << text;
    EXPECT_NE(text.find("Nothing was run"), std::string::npos) << text;
    // shop still has its tables
    EXPECT_TRUE(conn->database()->execute("SELECT * FROM orders", 0).success());
}

// a cut list would leave tables out, and the diff would offer to drop them
TEST_F(McpToolsTest, DiffSchemaRefusesAnIncompleteSide) {
    dearsql::ConnectionInfo info;
    info.type = dearsql::DatabaseType::SQLITE;
    info.path = ":memory:";
    auto big = dearsql::makeConnection(info);
    ASSERT_TRUE(big->open().first);
    std::string ddl;
    for (int i = 0; i < 201; ++i)
        ddl += std::format("CREATE TABLE t{} (id INTEGER PRIMARY KEY);", i);
    ASSERT_TRUE(big->database()->execute(ddl, 0).success());
    TwoConnectionHost two;
    two.conns = {{"shop", conn}, {"big", big}};
    mcp::Server s(two);
    auto r = s.callTool("diff_schema", {{"connection", "shop"}, {"otherConnection", "big"}});
    const std::string text = r["content"][0]["text"];
    EXPECT_TRUE(r["isError"].get<bool>()) << text;
    EXPECT_EQ(text.find("DROP TABLE"), std::string::npos) << text;
}

namespace {
    // the one-shot cli's shape: connect saves, under the name it is given
    class SavingHost : public OneConnectionHost {
    public:
        using OneConnectionHost::OneConnectionHost;
        std::vector<std::string> saved;
        std::string remember(const std::string& name, const std::string& saveAs) override {
            saved.push_back(name + " as " + saveAs);
            return "";
        }
    };
} // namespace

// #114: `dearsql connect <url> --name x` meant "save it as x", not "open x"
TEST_F(McpToolsTest, ConnectSavesUnderTheGivenName) {
    SavingHost saving(conn);
    mcp::Server s(saving, false);
    auto ok = [&](const nlohmann::json& args) { return !s.callTool("connect", args)["isError"]; };

    EXPECT_TRUE(ok({{"connection", "shop"}, {"name", "myapp_prod"}}));
    EXPECT_TRUE(ok({{"connection", "shop"}, {"save-as", "other"}}));
    EXPECT_TRUE(ok({{"name", "shop"}})); // an agent's older call: open only, nothing saved
    EXPECT_EQ(saving.saved, (std::vector<std::string>{"shop as myapp_prod", "shop as other"}));
}

namespace {
    // the gui's answers: absolute paths only, and the user approves (or not) each file
    class GuiLikeHost : public OneConnectionHost {
    public:
        using OneConnectionHost::OneConnectionHost;
        bool relativePaths() override {
            return false;
        }
        std::string approveWrite(const std::string& key, const std::string&) override {
            asked.push_back(key);
            return refuse ? "the user said no" : "";
        }
        std::vector<std::string> asked;
        bool refuse = false;
    };
} // namespace

TEST_F(McpToolsTest, ExportQuerySavesAnExcelFile) {
    const auto path = (std::filesystem::temp_directory_path() / "dearsql_mcp_export.xlsx").string();
    std::filesystem::remove(path);
    auto [text, err] = call("export_query", {{"sql", "SELECT id, email FROM users ORDER BY id"},
                                             {"path", path},
                                             {"sheet", "Users"}});
    ASSERT_FALSE(err) << text;
    EXPECT_NE(text.find("Saved 120 rows x 2 columns"), std::string::npos) << text;

    OpenXLSX::XLDocument doc;
    doc.open(path);
    auto ws = doc.workbook().worksheet("Users");
    EXPECT_EQ(ws.cell("A1").value().get<std::string>(), "id");
    EXPECT_EQ(ws.cell("A2").value().type(), OpenXLSX::XLValueType::Integer); // a number, not text
    EXPECT_EQ(ws.cell("B121").value().get<std::string>(), "u120@x.io");
    doc.close();

    // the file is there now: not replaced unless asked
    auto [again, err2] = call("export_query", {{"sql", "SELECT 1"}, {"path", path}});
    EXPECT_TRUE(err2);
    EXPECT_NE(again.find("already exists"), std::string::npos) << again;
    auto [replaced, err3] =
        call("export_query", {{"sql", "SELECT 1 AS one, '2026-07-01' AS day, '007' AS code"},
                              {"path", path},
                              {"overwrite", true}});
    EXPECT_FALSE(err3) << replaced;
    {
        // a date column is written as dates; text that only looks numeric stays text
        OpenXLSX::XLDocument book;
        book.open(path);
        auto sheet = book.workbook().worksheet("Sheet1");
        EXPECT_NE(sheet.cell("B2").value().type(), OpenXLSX::XLValueType::String);
        EXPECT_EQ(sheet.cell("C2").value().get<std::string>(), "007");
        book.close();
    }

    // reads only, and only .xlsx
    auto [write, err4] = call("export_query", {{"sql", "DELETE FROM users"}, {"path", path + "2.xlsx"}});
    EXPECT_TRUE(err4);
    EXPECT_NE(write.find("read-only"), std::string::npos) << write;
    auto [csv, err5] = call("export_query", {{"sql", "SELECT 1"}, {"path", path + ".csv"}});
    EXPECT_TRUE(err5);
    std::filesystem::remove(path);
}

TEST_F(McpToolsTest, ExportQueryInTheAppAsksForAnAbsolutePathAndApproval) {
    GuiLikeHost gui(conn);
    mcp::Server app(gui);
    const auto text = [&](nlohmann::json args) {
        auto r = app.callTool("export_query", args);
        return std::pair{r["content"][0]["text"].get<std::string>(), r["isError"].get<bool>()};
    };
    auto [relative, err] = text({{"sql", "SELECT 1"}, {"path", "out.xlsx"}});
    EXPECT_TRUE(err);
    EXPECT_NE(relative.find("absolute path"), std::string::npos) << relative;
    EXPECT_TRUE(gui.asked.empty()); // refused before asking anyone

    const auto path = (std::filesystem::temp_directory_path() / "dearsql_mcp_export_gui.xlsx").string();
    std::filesystem::remove(path);
    gui.refuse = true;
    auto [no, err2] = text({{"sql", "SELECT 1"}, {"path", path}});
    EXPECT_TRUE(err2);
    EXPECT_NE(no.find("Not saved: the user said no"), std::string::npos) << no;
    EXPECT_FALSE(std::filesystem::exists(path));
    // approval is keyed by the file, never the connection, so it cannot unlock database writes
    ASSERT_EQ(gui.asked.size(), 1u);
    EXPECT_EQ(gui.asked[0], path);

    gui.refuse = false;
    auto [yes, err3] = text({{"sql", "SELECT 1"}, {"path", path}});
    EXPECT_FALSE(err3) << yes;
    EXPECT_TRUE(std::filesystem::exists(path));
    std::filesystem::remove(path);
}

TEST_F(McpToolsTest, AgentLabelsAndManagesOnlyItsOwnConnections) {
    LabelledHost host(conn);
    mcp::Server s(host, true);
    auto text = [](const nlohmann::json& r) { return r["content"][0]["text"].get<std::string>(); };

    // it sees the labels, and which ones are its own
    auto r = s.callTool("list_connections", nlohmann::json::object());
    EXPECT_NE(text(r).find("shop  sqlite  open  tag prod\n"), std::string::npos) << text(r);
    EXPECT_NE(text(r).find("scratch  postgresql  closed  tag agent-docker (yours)"), std::string::npos) << text(r);

    // a label it picks stays under agent; the colour defaults to purple and must be a palette key
    r = s.callTool("add_connection", {{"url", "postgres://me@localhost/shop"}, {"tag", "docker"}});
    EXPECT_EQ(host.savedLabel, "agent-docker purple");
    s.callTool("add_connection", {{"url", "postgres://me@localhost/shop"}});
    EXPECT_EQ(host.savedLabel, "agent purple");
    r = s.callTool("add_connection", {{"url", "postgres://me@localhost/shop"}, {"color", "pink"}});
    EXPECT_TRUE(r["isError"].get<bool>());

    // the user's own: refused before the user is even asked
    r = s.callTool("update_connection", {{"connection", "shop"}, {"name", "mine"}});
    EXPECT_TRUE(r["isError"].get<bool>());
    EXPECT_NE(text(r).find("the user's connection (tag prod)"), std::string::npos) << text(r);
    r = s.callTool("remove_connection", {{"connection", "shop"}});
    EXPECT_TRUE(r["isError"].get<bool>());
    EXPECT_TRUE(host.changed.empty());

    // its own: changed, keeping what it did not name; a new tag stays under agent
    r = s.callTool("update_connection", {{"connection", "scratch"}, {"tag", "test"}, {"color", "green"}});
    EXPECT_FALSE(r["isError"].get<bool>()) << text(r);
    r = s.callTool("update_connection", {{"connection", "scratch"}, {"name", "old"}});
    EXPECT_TRUE(r["isError"].get<bool>()); // taken
    r = s.callTool("remove_connection", {{"connection", "old"}});
    EXPECT_FALSE(r["isError"].get<bool>()) << text(r);
    ASSERT_EQ(host.changed.size(), 2u);
    EXPECT_EQ(host.changed[0], "update scratch scratch agent-test green");
    EXPECT_EQ(host.changed[1], "remove old");

    auto listed = s.handle({{"jsonrpc", "2.0"}, {"id", 1}, {"method", "tools/list"}}).dump();
    EXPECT_NE(listed.find("update_connection"), std::string::npos);
    EXPECT_NE(listed.find("remove_connection"), std::string::npos);
}
