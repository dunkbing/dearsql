#include "utils/cli_command.hpp"
#include <cstdlib>
#include <filesystem>
#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

TEST(CliCommand, InstallsAndRepointsLink) {
    if (!CliCommand::supported())
        GTEST_SKIP();
    const auto dir = std::filesystem::temp_directory_path() / "dearsql_cli_test" / "bin";
    std::filesystem::remove_all(dir.parent_path());
    const auto link = dir / "dearsql";
    setenv("DEARSQL_CLI_LINK", link.c_str(), 1);

    EXPECT_FALSE(CliCommand::installed());
    ASSERT_EQ(CliCommand::install(), "");
    EXPECT_TRUE(CliCommand::installed());

    // a stale link to something else is replaced
    std::filesystem::remove(link);
    std::filesystem::create_symlink("/bin/sh", link);
    EXPECT_FALSE(CliCommand::installed());
    ASSERT_EQ(CliCommand::install(), "");
    EXPECT_TRUE(CliCommand::installed());

    unsetenv("DEARSQL_CLI_LINK");
    std::filesystem::remove_all(dir.parent_path());
}

// `dearsql upgrade` installs as root what the manifest names: only a github.com url with a
// real sha256 is accepted
TEST(CliCommand, ReleaseAssetIsValidated) {
    const std::string sha(64, 'a');
    auto manifest = [](nlohmann::json entry) {
        return nlohmann::json{{"downloads", {{"freebsd-amd64", std::move(entry)}}}};
    };
    const auto ok = CliCommand::releaseAsset(
        manifest({{"url", "https://github.com/dunkbing/dearsql/releases/download/v1/d.pkg"},
                  {"sha256", sha}}),
        "freebsd-amd64");
    ASSERT_TRUE(ok);
    EXPECT_EQ(ok->path, "/dunkbing/dearsql/releases/download/v1/d.pkg");
    EXPECT_EQ(ok->sha256, sha);

    // missing: no downloads, no entry for this platform, or not an object
    EXPECT_FALSE(CliCommand::releaseAsset(nlohmann::json{{"version", "1"}}, "freebsd-amd64"));
    EXPECT_FALSE(CliCommand::releaseAsset(manifest({{"url", "x"}}), "linux-x86_64"));
    EXPECT_FALSE(CliCommand::releaseAsset(manifest("https://github.com/a"), "freebsd-amd64"));
    // another host, plain http, a look-alike host, or no path
    for (const char* url : {"https://evil.example/d.pkg", "http://github.com/d.pkg",
                            "https://github.com.evil.example/d.pkg", "https://github.com/"})
        EXPECT_FALSE(
            CliCommand::releaseAsset(manifest({{"url", url}, {"sha256", sha}}), "freebsd-amd64"))
            << url;
    // a checksum that `sha256 -q` could never print
    const std::string url = "https://github.com/d.pkg";
    for (const std::string bad : {std::string(63, 'a'), std::string(64, 'A'), std::string(64, 'g'),
                                  std::string(63, 'a') + "'"})
        EXPECT_FALSE(
            CliCommand::releaseAsset(manifest({{"url", url}, {"sha256", bad}}), "freebsd-amd64"))
            << bad;
    EXPECT_FALSE(
        CliCommand::releaseAsset(manifest({{"url", url}, {"sha256", 42}}), "freebsd-amd64"));
}
