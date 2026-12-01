#include "utils/session_store.hpp"
#include "utils/crypto.hpp"
#include "utils/master_secret.hpp"

#include <chrono>
#include <spdlog/spdlog.h>
#include <openssl/evp.h>
#include <sqlite3.h>

namespace {
    // a change batches with the ones after it for this long
    constexpr auto kDebounce = std::chrono::milliseconds(300);

    struct Stmt {
        sqlite3_stmt* s = nullptr;
        Stmt(sqlite3* db, const char* sql) {
            if (sqlite3_prepare_v2(db, sql, -1, &s, nullptr) != SQLITE_OK)
                spdlog::error("session: {}: {}", sql, sqlite3_errmsg(db));
        }
        ~Stmt() {
            sqlite3_finalize(s);
        }
        Stmt(const Stmt&) = delete;
        Stmt& operator=(const Stmt&) = delete;
        explicit operator bool() const {
            return s != nullptr;
        }
        void text(int i, const std::string& v) const {
            sqlite3_bind_text(s, i, v.data(), static_cast<int>(v.size()), SQLITE_STATIC);
        }
        void num(int i, std::int64_t v) const {
            sqlite3_bind_int64(s, i, v);
        }
        std::string col(int i) const {
            const auto* p = reinterpret_cast<const char*>(sqlite3_column_text(s, i));
            return p ? std::string(p, sqlite3_column_bytes(s, i)) : std::string{};
        }
        bool step() const {
            return sqlite3_step(s) == SQLITE_ROW;
        }
        void reset() const {
            sqlite3_reset(s);
            sqlite3_clear_bindings(s);
        }
    };
} // namespace

SessionStore::SessionStore(const std::filesystem::path& file) {
    std::error_code ec;
    std::filesystem::create_directories(file.parent_path(), ec);
    if (sqlite3_open_v2(file.string().c_str(), &db_,
                        SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE | SQLITE_OPEN_FULLMUTEX,
                        nullptr) != SQLITE_OK) {
        spdlog::error("session: cannot open {}: {}", file.string(),
                      db_ ? sqlite3_errmsg(db_) : "out of memory");
        sqlite3_close(db_);
        db_ = nullptr;
        return;
    }
    // wal + normal: a commit is an append with no fsync, so a batch costs microseconds;
    // a power cut can lose the last batch, never corrupt the file
    exec("PRAGMA journal_mode = WAL");
    exec("PRAGMA synchronous = NORMAL");
    exec("CREATE TABLE IF NOT EXISTS tabs (key INTEGER PRIMARY KEY, workspace INTEGER NOT NULL, "
         "position INTEGER NOT NULL, kind INTEGER NOT NULL, name TEXT NOT NULL, "
         "connection_id INTEGER NOT NULL, database TEXT NOT NULL, schema TEXT NOT NULL, "
         "state TEXT NOT NULL)");
    // drafts can hold secrets (AUTH, CREATE USER ... PASSWORD): sealed like saved credentials,
    // with a key from the install's master secret (already read by AppState at launch)
    if (const auto& secret = MasterSecret::get(); !secret.empty()) {
        const std::string input = "dearsql/session-drafts/" + secret;
        unsigned char digest[EVP_MAX_MD_SIZE];
        unsigned int len = 0;
        if (EVP_Digest(input.data(), input.size(), digest, &len, EVP_sha256(), nullptr) == 1)
            key_.assign(reinterpret_cast<char*>(digest), len);
    }
    if (key_.empty())
        spdlog::warn("session: no master secret, unsaved text is not kept");
    exec("DROP TABLE IF EXISTS drafts"); // plain text, from before drafts were sealed
    exec("CREATE TABLE IF NOT EXISTS sealed_drafts (key INTEGER PRIMARY KEY, text TEXT NOT NULL)");
    exec("CREATE TABLE IF NOT EXISTS active (workspace INTEGER PRIMARY KEY, key INTEGER)");
    exec("CREATE TABLE IF NOT EXISTS meta (name TEXT PRIMARY KEY, value TEXT)");

    if (Stmt q(db_, "SELECT COALESCE(MAX(key), 0) FROM tabs"); q && q.step())
        nextKey_ = sqlite3_column_int64(q.s, 0) + 1;
    if (Stmt q(db_, "SELECT value FROM meta WHERE name = 'restoring'"); q && q.step())
        lastRestoreCrashed_ = q.col(0) == "1";

    writer_ = std::thread([this] { writerLoop(); });
}

SessionStore::~SessionStore() {
    {
        std::lock_guard lock(mutex_);
        stop_ = true;
    }
    wake_.notify_all();
    if (writer_.joinable())
        writer_.join();
    sqlite3_close(db_);
}

void SessionStore::exec(const char* sql) {
    char* err = nullptr;
    if (sqlite3_exec(db_, sql, nullptr, nullptr, &err) != SQLITE_OK) {
        spdlog::error("session: {}: {}", sql, err ? err : "");
        sqlite3_free(err);
    }
}

std::vector<SavedTab> SessionStore::load(const int workspace, std::int64_t* activeKey) {
    std::vector<SavedTab> out;
    if (!db_)
        return out;
    flush(); // a switch back must see what the switch away just queued
    Stmt q(db_, "SELECT t.key, t.kind, t.name, t.connection_id, t.database, t.schema, t.state, "
                "d.text, d.key IS NOT NULL FROM tabs t LEFT JOIN sealed_drafts d ON d.key = t.key "
                "WHERE t.workspace = ? ORDER BY t.position");
    if (!q)
        return out;
    q.num(1, workspace);
    while (q.step()) {
        SavedTab t;
        t.key = sqlite3_column_int64(q.s, 0);
        t.kind = sqlite3_column_int(q.s, 1);
        t.name = q.col(2);
        t.connectionId = sqlite3_column_int(q.s, 3);
        t.database = q.col(4);
        t.schema = q.col(5);
        t.state = q.col(6);
        if (sqlite3_column_int(q.s, 8) && !key_.empty()) {
            try {
                t.draft = CryptoUtils::decrypt(q.col(7), key_);
            } catch (const std::exception& e) { // sealed with another key (a new install)
                spdlog::warn("session: unsaved text of '{}' could not be read: {}", t.name,
                             e.what());
            }
        }
        out.push_back(std::move(t));
    }
    if (activeKey) {
        *activeKey = 0;
        Stmt a(db_, "SELECT key FROM active WHERE workspace = ?");
        a.num(1, workspace);
        if (a && a.step())
            *activeKey = sqlite3_column_int64(a.s, 0);
    }
    return out;
}

std::int64_t SessionStore::newKey() {
    return nextKey_++;
}

void SessionStore::saveTabs(const int workspace, std::vector<SavedTab> tabs,
                            const std::int64_t activeKey) {
    if (!db_)
        return;
    {
        std::lock_guard lock(mutex_);
        pendingTabs_[workspace] = TabList{std::move(tabs), activeKey};
    }
    wake_.notify_all();
}

void SessionStore::saveDraft(const std::int64_t key, std::optional<std::string> text) {
    if (!db_)
        return;
    {
        std::lock_guard lock(mutex_);
        pendingDrafts_[key] = std::move(text);
    }
    wake_.notify_all();
}

void SessionStore::beginRestore() {
    if (!db_)
        return;
    {
        std::lock_guard lock(mutex_);
        pendingRestoring_ = true;
    }
    flush(); // on disk before the tabs open, or a crash while opening repeats forever
}

void SessionStore::restoreSucceeded() {
    if (!db_)
        return;
    {
        std::lock_guard lock(mutex_);
        pendingRestoring_ = false;
    }
    wake_.notify_all();
}

void SessionStore::flush() {
    if (!db_)
        return;
    std::unique_lock lock(mutex_);
    flushNow_ = true;
    wake_.notify_all();
    idle_.wait(lock, [this] {
        return !writing_ && pendingTabs_.empty() && pendingDrafts_.empty() &&
               !pendingRestoring_.has_value();
    });
    flushNow_ = false;
}

void SessionStore::writerLoop() {
    std::unique_lock lock(mutex_);
    for (;;) {
        const auto pending = [this] {
            return !pendingTabs_.empty() || !pendingDrafts_.empty() ||
                   pendingRestoring_.has_value();
        };
        wake_.wait(lock, [&] { return stop_ || pending(); });
        if (!pending() && stop_)
            return;
        // let a burst of edits land in one batch
        wake_.wait_for(lock, kDebounce, [this] { return stop_ || flushNow_; });

        auto tabs = std::move(pendingTabs_);
        auto drafts = std::move(pendingDrafts_);
        auto restoring = pendingRestoring_;
        pendingTabs_.clear();
        pendingDrafts_.clear();
        pendingRestoring_.reset();
        writing_ = true;
        lock.unlock();
        write(tabs, drafts, restoring);
        lock.lock();
        writing_ = false;
        idle_.notify_all();
    }
}

void SessionStore::write(std::map<int, TabList>& tabs,
                         std::map<std::int64_t, std::optional<std::string>>& drafts,
                         const std::optional<bool> restoring) {
    const auto start = std::chrono::steady_clock::now();
    exec("BEGIN");
    if (!tabs.empty()) {
        Stmt del(db_, "DELETE FROM tabs WHERE workspace = ?");
        Stmt ins(db_, "INSERT OR REPLACE INTO tabs (key, workspace, position, kind, name, "
                      "connection_id, database, schema, state) VALUES (?,?,?,?,?,?,?,?,?)");
        Stmt act(db_, "INSERT OR REPLACE INTO active (workspace, key) VALUES (?, ?)");
        for (auto& [workspace, list] : tabs) {
            del.num(1, workspace);
            del.step();
            del.reset();
            int position = 0;
            for (const auto& t : list.tabs) {
                ins.num(1, t.key);
                ins.num(2, workspace);
                ins.num(3, position++);
                ins.num(4, t.kind);
                ins.text(5, t.name);
                ins.num(6, t.connectionId);
                ins.text(7, t.database);
                ins.text(8, t.schema);
                ins.text(9, t.state);
                ins.step();
                ins.reset();
            }
            act.num(1, workspace);
            act.num(2, list.activeKey);
            act.step();
            act.reset();
        }
        // a closed tab takes its draft with it
        exec("DELETE FROM sealed_drafts WHERE key NOT IN (SELECT key FROM tabs)");
    }
    if (!drafts.empty()) {
        Stmt put(db_, "INSERT OR REPLACE INTO sealed_drafts (key, text) VALUES (?, ?)");
        Stmt drop(db_, "DELETE FROM sealed_drafts WHERE key = ?");
        for (const auto& [key, text] : drafts) {
            std::string sealed;
            if (text && !key_.empty()) {
                try {
                    sealed = CryptoUtils::encrypt(*text, key_);
                } catch (const std::exception& e) {
                    spdlog::warn("session: unsaved text not kept: {}", e.what());
                }
            }
            const Stmt& s = sealed.empty() ? drop : put; // never plain text
            s.num(1, key);
            if (!sealed.empty())
                s.text(2, sealed);
            s.step();
            s.reset();
        }
    }
    if (restoring) {
        exec(*restoring ? "INSERT OR REPLACE INTO meta VALUES ('restoring', '1')"
                        : "DELETE FROM meta WHERE name = 'restoring'");
    }
    exec("COMMIT");
    spdlog::debug("session: saved {} tab list(s), {} draft(s) in {} us", tabs.size(),
                  drafts.size(),
                  std::chrono::duration_cast<std::chrono::microseconds>(
                      std::chrono::steady_clock::now() - start)
                      .count());
}
