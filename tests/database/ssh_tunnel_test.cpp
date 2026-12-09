#include "database/postgresql.hpp"
#include "database/ssh_tunnel.hpp"

#include <chrono>
#include <cstdlib>
#include <gtest/gtest.h>
#include <string>
#include <thread>

namespace {
    struct SSHTunnelTestConfig {
        std::string sshHost;
        int sshPort = 22;
        std::string sshUser;
        std::string sshPassword;
        std::string sshKeyPath;
        std::string sshKeyEncPath;
        std::string sshKeyPassphrase;
        std::string pgRemoteHost; // container name reachable from SSH server
        int pgRemotePort = 5432;
        std::string pgDatabase;
        std::string pgUser;
        std::string pgPassword;
    };

    std::optional<SSHTunnelTestConfig> loadSSHTunnelConfig() {
        SSHTunnelTestConfig cfg;

        const char* sshHost = std::getenv("DEARSQL_TEST_SSH_HOST");
        const char* sshPort = std::getenv("DEARSQL_TEST_SSH_PORT");
        const char* sshUser = std::getenv("DEARSQL_TEST_SSH_USER");
        const char* sshPassword = std::getenv("DEARSQL_TEST_SSH_PASSWORD");
        const char* sshKey = std::getenv("DEARSQL_TEST_SSH_KEY");
        const char* pgRemoteHost = std::getenv("DEARSQL_TEST_SSH_PG_REMOTE_HOST");

        if (!sshHost || !sshUser)
            return std::nullopt;

        cfg.sshHost = sshHost;
        if (sshPort && *sshPort != '\0')
            cfg.sshPort = std::stoi(sshPort);
        cfg.sshUser = sshUser;
        if (sshPassword)
            cfg.sshPassword = sshPassword;
        if (sshKey && *sshKey != '\0')
            cfg.sshKeyPath = sshKey;
        const char* sshKeyEnc = std::getenv("DEARSQL_TEST_SSH_KEY_ENC");
        const char* sshKeyPassphrase = std::getenv("DEARSQL_TEST_SSH_KEY_PASSPHRASE");
        if (sshKeyEnc && *sshKeyEnc != '\0')
            cfg.sshKeyEncPath = sshKeyEnc;
        if (sshKeyPassphrase)
            cfg.sshKeyPassphrase = sshKeyPassphrase;
        if (pgRemoteHost && *pgRemoteHost != '\0')
            cfg.pgRemoteHost = pgRemoteHost;
        else
            cfg.pgRemoteHost = "dearsql-postgres-test";

        // PostgreSQL target (via Docker network)
        const char* pgDb = std::getenv("DEARSQL_TEST_PG_DB");
        const char* pgUser = std::getenv("DEARSQL_TEST_PG_USER");
        const char* pgPass = std::getenv("DEARSQL_TEST_PG_PASSWORD");

        cfg.pgDatabase = pgDb ? pgDb : "dearsql_test";
        cfg.pgUser = pgUser ? pgUser : "postgres";
        if (pgPass)
            cfg.pgPassword = pgPass;
        cfg.pgRemotePort = 5432; // internal container port

        return cfg;
    }
} // namespace

class SSHTunnelTest : public ::testing::Test {
protected:
    void SetUp() override {
        auto cfgOpt = loadSSHTunnelConfig();
        if (!cfgOpt.has_value())
            GTEST_SKIP() << "SSH tunnel test env vars not set "
                         << "(DEARSQL_TEST_SSH_HOST, DEARSQL_TEST_SSH_USER)";

        config = *cfgOpt;
    }

    SSHTunnelTestConfig config;
};

TEST_F(SSHTunnelTest, TunnelWithPrivateKeyConnectsToPostgres) {
    if (config.sshKeyPath.empty())
        GTEST_SKIP() << "SSH private key not available (DEARSQL_TEST_SSH_KEY not set)";

    DatabaseConnectionInfo connInfo;
    connInfo.name = "SSHTunnelKeyTest";
    connInfo.type = DatabaseType::POSTGRESQL;
    connInfo.host = config.pgRemoteHost;
    connInfo.port = config.pgRemotePort;
    connInfo.database = config.pgDatabase;
    connInfo.username = config.pgUser;
    connInfo.password = config.pgPassword;
    connInfo.sslmode = SslMode::Disable;

    connInfo.ssh.enabled = true;
    connInfo.ssh.host = config.sshHost;
    connInfo.ssh.port = config.sshPort;
    connInfo.ssh.username = config.sshUser;
    connInfo.ssh.authMethod = SSHAuthMethod::PrivateKey;
    connInfo.ssh.privateKeyPath = config.sshKeyPath;

    auto database = std::make_shared<PostgresDatabase>(connInfo);

    bool connected = false;
    std::string lastError;
    for (int attempt = 0; attempt < 15; ++attempt) {
        auto [ok, err] = database->connect();
        if (ok) {
            connected = true;
            break;
        }
        lastError = err;
        // auto-create DB if needed
        if (lastError.find("does not exist") != std::string::npos) {
            auto adminInfo = connInfo;
            adminInfo.database = "postgres";
            auto admin = std::make_shared<PostgresDatabase>(adminInfo);
            if (auto [aok, _] = admin->connect(); aok) {
                admin->createDatabase(config.pgDatabase);
                admin->disconnect();
            }
        }
        std::this_thread::sleep_for(std::chrono::seconds(1));
    }
    ASSERT_TRUE(connected) << "SSH tunnel (key) + PostgreSQL connection failed: " << lastError;
    EXPECT_TRUE(database->isConnected());

    auto result = database->executeQuery("SELECT 1 AS tunnel_test");
    ASSERT_TRUE(result.success()) << result.errorMessage();
    ASSERT_FALSE(result.empty());
    EXPECT_EQ(result[0].tableData[0][0], "1");

    database->disconnect();
}

TEST_F(SSHTunnelTest, TunnelWithPasswordConnectsToPostgres) {
    if (config.sshPassword.empty())
        GTEST_SKIP() << "SSH password not available (DEARSQL_TEST_SSH_PASSWORD not set)";

    DatabaseConnectionInfo connInfo;
    connInfo.name = "SSHTunnelPassTest";
    connInfo.type = DatabaseType::POSTGRESQL;
    connInfo.host = config.pgRemoteHost;
    connInfo.port = config.pgRemotePort;
    connInfo.database = config.pgDatabase;
    connInfo.username = config.pgUser;
    connInfo.password = config.pgPassword;
    connInfo.sslmode = SslMode::Disable;

    connInfo.ssh.enabled = true;
    connInfo.ssh.host = config.sshHost;
    connInfo.ssh.port = config.sshPort;
    connInfo.ssh.username = config.sshUser;
    connInfo.ssh.authMethod = SSHAuthMethod::Password;
    connInfo.ssh.password = config.sshPassword;

    auto database = std::make_shared<PostgresDatabase>(connInfo);

    bool connected = false;
    std::string lastError;
    for (int attempt = 0; attempt < 15; ++attempt) {
        auto [ok, err] = database->connect();
        if (ok) {
            connected = true;
            break;
        }
        lastError = err;
        if (lastError.find("does not exist") != std::string::npos) {
            auto adminInfo = connInfo;
            adminInfo.database = "postgres";
            auto admin = std::make_shared<PostgresDatabase>(adminInfo);
            if (auto [aok, _] = admin->connect(); aok) {
                admin->createDatabase(config.pgDatabase);
                admin->disconnect();
            }
        }
        std::this_thread::sleep_for(std::chrono::seconds(1));
    }
    ASSERT_TRUE(connected) << "SSH tunnel (password) + PostgreSQL connection failed: " << lastError;
    EXPECT_TRUE(database->isConnected());

    auto result = database->executeQuery("SELECT 1 AS tunnel_test");
    ASSERT_TRUE(result.success()) << result.errorMessage();
    ASSERT_FALSE(result.empty());
    EXPECT_EQ(result[0].tableData[0][0], "1");

    // the live info points at the tunnel; what is edited and saved keeps the remote server
    EXPECT_EQ(database->getConnectionInfo().host, "127.0.0.1");
    EXPECT_NE(database->getConnectionInfo().port, config.pgRemotePort);
    EXPECT_EQ(database->savedConnectionInfo().host, config.pgRemoteHost);
    EXPECT_EQ(database->savedConnectionInfo().port, config.pgRemotePort);

    database->disconnect();
}

TEST_F(SSHTunnelTest, TunnelWithPassphraseProtectedKeyStartsAndStops) {
    if (config.sshKeyEncPath.empty() || config.sshKeyPassphrase.empty())
        GTEST_SKIP() << "Encrypted SSH key not available "
                     << "(DEARSQL_TEST_SSH_KEY_ENC, DEARSQL_TEST_SSH_KEY_PASSPHRASE not set)";

    SSHTunnel tunnel;

    SSHConfig ssh;
    ssh.enabled = true;
    ssh.host = config.sshHost;
    ssh.port = config.sshPort;
    ssh.username = config.sshUser;
    ssh.authMethod = SSHAuthMethod::PrivateKey;
    ssh.privateKeyPath = config.sshKeyEncPath;
    ssh.password = config.sshKeyPassphrase;

    auto [ok, err] = tunnel.start(ssh, config.pgRemoteHost, config.pgRemotePort);
    ASSERT_TRUE(ok) << "SSH tunnel with encrypted key failed: " << err;
    EXPECT_TRUE(tunnel.isRunning());
    EXPECT_GT(tunnel.localPort(), 0);

    tunnel.stop();
    EXPECT_FALSE(tunnel.isRunning());
}

TEST_F(SSHTunnelTest, PassphraseProtectedKeyWithoutPassphraseFailsWithDetail) {
    if (config.sshKeyEncPath.empty())
        GTEST_SKIP() << "Encrypted SSH key not available (DEARSQL_TEST_SSH_KEY_ENC not set)";

    SSHTunnel tunnel;

    SSHConfig ssh;
    ssh.enabled = true;
    ssh.host = config.sshHost;
    ssh.port = config.sshPort;
    ssh.username = config.sshUser;
    ssh.authMethod = SSHAuthMethod::PrivateKey;
    ssh.privateKeyPath = config.sshKeyEncPath;
    // no passphrase: ssh has no tty and no askpass, so auth must fail

    auto [ok, err] = tunnel.start(ssh, config.pgRemoteHost, config.pgRemotePort);
    EXPECT_FALSE(ok);
    EXPECT_FALSE(tunnel.isRunning());
    // the auth failure is named, not a generic fallback
    EXPECT_NE(err.find("SSH authentication failed"), std::string::npos) << "error was: " << err;
}

TEST_F(SSHTunnelTest, SSHTunnelClassStartsAndStops) {
    if (config.sshKeyPath.empty())
        GTEST_SKIP() << "SSH private key not available (DEARSQL_TEST_SSH_KEY not set)";

    SSHTunnel tunnel;

    SSHConfig ssh;
    ssh.enabled = true;
    ssh.host = config.sshHost;
    ssh.port = config.sshPort;
    ssh.username = config.sshUser;
    ssh.authMethod = SSHAuthMethod::PrivateKey;
    ssh.privateKeyPath = config.sshKeyPath;

    auto [ok, err] = tunnel.start(ssh, config.pgRemoteHost, config.pgRemotePort);
    ASSERT_TRUE(ok) << "SSH tunnel start failed: " << err;
    EXPECT_TRUE(tunnel.isRunning());
    EXPECT_GT(tunnel.localPort(), 0);

    tunnel.stop();
    EXPECT_FALSE(tunnel.isRunning());
}

// pools open several connections through one tunnel: they share one ssh session, so
// run them at once, with results big enough to fill the channel window
TEST_F(SSHTunnelTest, OneTunnelCarriesConcurrentConnections) {
    if (config.sshPassword.empty() && config.sshKeyPath.empty())
        GTEST_SKIP() << "no SSH credentials (DEARSQL_TEST_SSH_PASSWORD or DEARSQL_TEST_SSH_KEY)";

    SSHConfig ssh;
    ssh.enabled = true;
    ssh.host = config.sshHost;
    ssh.port = config.sshPort;
    ssh.username = config.sshUser;
    if (!config.sshKeyPath.empty()) {
        ssh.authMethod = SSHAuthMethod::PrivateKey;
        ssh.privateKeyPath = config.sshKeyPath;
    } else {
        ssh.password = config.sshPassword;
    }
    SSHTunnel tunnel;
    auto [started, startError] = tunnel.start(ssh, config.pgRemoteHost, config.pgRemotePort);
    ASSERT_TRUE(started) << startError;

    DatabaseConnectionInfo info;
    info.type = DatabaseType::POSTGRESQL;
    info.host = "127.0.0.1";
    info.port = tunnel.localPort();
    info.database = "postgres";
    info.username = config.pgUser;
    info.password = config.pgPassword;
    info.sslmode = SslMode::Disable;

    std::vector<std::string> results(3);
    std::vector<std::thread> threads;
    for (size_t i = 0; i < results.size(); ++i) {
        threads.emplace_back([&, i] {
            auto db = std::make_shared<PostgresDatabase>(info);
            if (auto [ok, err] = db->connect(); !ok) {
                results[i] = "connect: " + err;
                return;
            }
            auto r = db->executeQuery(
                "SELECT count(*), sum(length(md5(g::text))) FROM generate_series(1, 200000) g "
                "CROSS JOIN pg_sleep(0.3)");
            results[i] = r.success() && !r.empty() ? r[0].tableData[0][0] : r.errorMessage();
            // and a wide result through the channel
            auto wide =
                db->executeQuery("SELECT repeat('x', 1000) FROM generate_series(1, 2000)", 0);
            if (!wide.success() || wide.empty() || wide[0].tableData.size() != 2000)
                results[i] = "wide: " + wide.errorMessage();
            db->disconnect();
        });
    }
    for (auto& t : threads)
        t.join();
    for (const auto& r : results)
        EXPECT_EQ(r, "200000");
    EXPECT_TRUE(tunnel.isRunning());
    tunnel.stop();
    EXPECT_FALSE(tunnel.isRunning());
}
