#pragma once
#include <sqlite3.h>
#include <cstdint>
#include <cstring>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace SOS2::State {
constexpr size_t originQuota = 5 * 1024 * 1024;
constexpr size_t profileQuota = 5 * 1024 * 1024; // within the 6 MiB database
using Items = std::vector<std::pair<std::u16string, std::u16string>>;

// A prepared statement: binding stops at the first failure, which step returns.
struct Statement {
    sqlite3_stmt *value = nullptr;
    int status = SQLITE_OK;

    Statement(sqlite3 *db, const char *sql) {
        status = sqlite3_prepare_v2(db, sql, -1, &value, nullptr);
    }

    ~Statement() { sqlite3_finalize(value); }

    Statement(const Statement &) = delete;
    Statement &operator=(const Statement &) = delete;

    void text(int index, std::string_view data) {
        if (status == SQLITE_OK)
            status = sqlite3_bind_text(value, index, data.empty() ? "" : data.data(),
                                       int(data.size()), SQLITE_TRANSIENT);
    }

    void blob(int index, const std::u16string &data) {
        if (status == SQLITE_OK)
            status = sqlite3_bind_blob(value, index,
                                       data.empty() ? static_cast<const void *>("") : data.data(),
                                       int(data.size() * 2), SQLITE_TRANSIENT);
    }

    void number(int index, int64_t number) {
        if (status == SQLITE_OK) status = sqlite3_bind_int64(value, index, number);
    }

    int step() { return status == SQLITE_OK ? sqlite3_step(value) : status; }

    int64_t number(int index) { return sqlite3_column_int64(value, index); }

    std::string text(int index) {
        auto *data = sqlite3_column_text(value, index);
        int size = sqlite3_column_bytes(value, index);
        return data ? std::string(reinterpret_cast<const char *>(data), size) : std::string();
    }

    std::u16string blob(int index) {
        int size = sqlite3_column_bytes(value, index);
        std::u16string result(size / 2, u'\0');
        if (size) memcpy(result.data(), sqlite3_column_blob(value, index), size);
        return result;
    }

    // Bytes as a blob, or NULL when there are none.
    void bytes(int index, std::span<const uint8_t> data) {
        if (status == SQLITE_OK)
            status = data.empty() ? sqlite3_bind_null(value, index)
                                  : sqlite3_bind_blob(value, index, data.data(), int(data.size()),
                                                      SQLITE_TRANSIENT);
    }

    // Until the next step.
    std::span<const uint8_t> bytes(int index) {
        auto *data = static_cast<const uint8_t *>(sqlite3_column_blob(value, index));
        return {data, data ? size_t(sqlite3_column_bytes(value, index)) : 0};
    }
};

inline bool exec(sqlite3 *db, const char *sql) {
    return sqlite3_exec(db, sql, nullptr, nullptr, nullptr) == SQLITE_OK;
}

// Ends a transaction: committed if it went well and the commit takes, else
// rolled back.
inline bool commit(sqlite3 *db, bool good) {
    if (good && exec(db, "COMMIT")) return true;
    exec(db, "ROLLBACK");
    return false;
}

// A connection of its own, for another thread, to the database that a Store
// at path has set up, or null until one has. It never creates tables. Its
// commits reach the durable copy as another page's do: Store::save notices
// the working copy's change counter.
sqlite3 *connect(const std::string &path);
// The bytes origin keeps in local storage and partition in the Cache API's
// records (web_cachestorage.cpp), as their quotas count them; -1 on failure.
int64_t storedBytes(sqlite3 *, std::string_view origin, std::string_view partition);
int64_t cacheBytes(sqlite3 *, std::string_view partition);

// Hosts supplied by WebKit are canonical ASCII/IDNA. Cookie sites are schemeful
// registrable domains; localStorage uses the complete scheme/host/port origin.
struct Address {
    std::string scheme, host, path = "/";
    unsigned port = 0; // Effective URL port: callers supply 80/443 when omitted.
    bool valid() const;

    bool secure() const { return scheme == "https"; }

    std::string origin() const;
};

std::string registrableDomain(std::string_view);
bool publicSuffix(std::string_view);
bool sameSite(const Address &, const Address &);

struct CookieContext {
    Address url, firstParty;
    bool sameSite = true, topLevel = false, safeMethod = true, dom = false, credentials = true,
         includeSecure = true;
};

class Store {
public:
    // The database pages share at path, in /session, and its durable copy.
    Store(const std::string &path, const std::string &durable);
    ~Store();
    Store(const Store &) = delete;
    Store &operator=(const Store &) = delete;
    bool available();
    // Brings the durable copy up to date once this page's changes have
    // settled; cheap when nothing is due. From the main loop.
    void save();
    // The version of an origin's local storage, which changes when a page,
    // possibly another one, changes its items. Unless Cached, first catch up
    // with the other pages: at most every 250 ms, or Now.
    enum class Look { Cached, Recent, Now };
    int64_t version(std::string_view origin, Look = Look::Recent);
    bool read(const std::string &origin, Items &);
    bool set(const std::string &origin, const std::u16string &key, const std::u16string &value);
    bool remove(const std::string &origin, const std::u16string &key);
    bool clear(const std::string &origin);
    bool setCookie(const CookieContext &, std::string_view header, int64_t now);
    // Every cookie of a site (a registrable domain), as Clear-Site-Data's
    // "cookies" removes them.
    bool clearCookies(std::string_view site);
    std::string cookies(const CookieContext &, int64_t now);

private:
    struct Impl;
    std::unique_ptr<Impl> impl;
};
}
