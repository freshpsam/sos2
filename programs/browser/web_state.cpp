#include "web_state.h"
#include "http_client.h"
#include <sos2/system.h>
#include <sqlite3.h>
#include <algorithm>
#include <array>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <fcntl.h>
#include <limits>
#include <map>
#include <mutex>
#include <optional>
#include <sys/stat.h>
#include <thread>
#include <unicode/utf8.h>
#include <unistd.h>

namespace SOS2::State {
namespace {
constexpr std::string_view suffixes[] = {
#include "../../third_party/publicsuffix/rules.inc"
};

using HTTP::lower;
using HTTP::trim;

bool hostValid(std::string_view host) {
    if (host.empty() || host.size() > 253 || host.front() == '.' || host.find("..") != host.npos)
        return false;
    for (char c : host)
        if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.'))
            return false;
    return true;
}

bool ipAddress(std::string_view host) { return host.find_first_not_of("0123456789.") == host.npos; }

bool domainMatches(std::string_view host, std::string_view domain) {
    return host == domain ||
           (!ipAddress(host) && host.size() > domain.size() && host.ends_with(domain) &&
            host[host.size() - domain.size() - 1] == '.');
}

bool pathMatches(std::string_view request, std::string_view cookie) {
    return request == cookie || (request.starts_with(cookie) &&
                                 (cookie.ends_with('/') || (request.size() > cookie.size() &&
                                                            request[cookie.size()] == '/')));
}

size_t suffixLength(std::string_view host) {
    if (host.empty()) return 0;
    // A DNS root dot stays part of the site identity but not the PSL lookup.
    if (host.ends_with('.')) return suffixLength(host.substr(0, host.size() - 1)) + 1;
    auto has = [](std::string_view value) {
        return std::binary_search(std::begin(suffixes), std::end(suffixes), value);
    };
    size_t result = host.size() - host.rfind('.') - 1;
    if (host.find('.') == host.npos) result = host.size();
    for (size_t at = 0; at < host.size();) {
        auto part = host.substr(at);
        auto dot = part.find('.');
        if (has("!" + std::string(part))) return dot == part.npos ? 0 : part.size() - dot - 1;
        if (part == "sos2.local" || has(part)) result = std::max(result, part.size());
        if (dot == part.npos) break;
        if (has("*." + std::string(part.substr(dot + 1)))) result = std::max(result, part.size());
        at += dot + 1;
    }
    return result;
}

bool originValid(std::string_view origin) {
    return origin.size() <= 512 &&
           (origin.starts_with("https://") || origin.starts_with("http://")) &&
           origin.find('\0') == origin.npos;
}

// The stamp initialize puts on the database: PRAGMA application_id ("SOS2")
// and user_version.
constexpr std::pair<int64_t, int64_t> ourStamp{0x534f5332, 2};

// The database's stamp, both 0 before it has one; nothing if it does not
// read.
std::optional<std::pair<int64_t, int64_t>> readStamp(sqlite3 *db) {
    Statement application(db, "PRAGMA application_id"), version(db, "PRAGMA user_version");
    if (application.step() != SQLITE_ROW || version.step() != SQLITE_ROW) return std::nullopt;
    return std::pair(application.number(0), version.number(0));
}

// The profile needs its full set of tables. Only an empty database gets
// a schema, and pages never extend a stored database on open.
bool hasTables(sqlite3 *db) {
    Statement tables(db, "SELECT count(*) FROM sqlite_master WHERE type='table' AND name IN "
                         "('local_items','cookies','versions','caches','cache_records','file_locks')");
    return tables.step() == SQLITE_ROW && tables.number(0) == 6;
}

// What every connection to the database sets.
void configure(sqlite3 *db) {
    sqlite3_busy_timeout(db, 5000);
    sqlite3_limit(db, SQLITE_LIMIT_LENGTH, 2 * originQuota + 4096);
    sqlite3_db_config(db, SQLITE_DBCONFIG_DEFENSIVE, 1, nullptr);
}

enum class SameSite { None, Lax, Strict };

struct Cookie {
    std::string name, value, domain, path;
    bool hostOnly = true, secure = false, httpOnly = false;
    SameSite sameSite = SameSite::Lax;
    int64_t expires = 0, created = 0;

    bool identity(const Cookie &other) const {
        return name == other.name && domain == other.domain && path == other.path;
    }

    bool operator==(const Cookie &) const = default;

    size_t size() const { return name.size() + value.size() + domain.size() + path.size() + 64; }
};

// Whether text is UTF-8, which document.cookie reads back as a string.
bool utf8(std::string_view text) {
    auto bytes = reinterpret_cast<const uint8_t *>(text.data());
    for (int32_t i = 0, length = static_cast<int32_t>(text.size()); i < length;) {
        UChar32 c;
        U8_NEXT(bytes, i, length, c); // negative for an ill-formed sequence
        if (c < 0) return false;
    }
    return true;
}

// Whether a lowered cookie name has a prefix that holds its cookie to more
// (RFC 6265bis 4.1.3).
bool prefixed(std::string_view lowered) {
    return lowered.starts_with("__secure-") || lowered.starts_with("__host-") ||
           lowered.starts_with("__http-");
}

// A cookie's name and value as browsers take them (RFC 6265bis 5.6, 5.7):
// UTF-8 without controls (tabs too: no request header may carry one) or ';',
// and no '=' in the name. A name may be empty but not with the value, and a
// nameless cookie must not read as a prefixed one in the Cookie header.
bool cookiePair(std::string_view name, std::string_view value) {
    if (name.size() + value.size() > 4096 || (name.empty() && value.empty()) || !utf8(name) ||
        !utf8(value))
        return false;
    for (unsigned char c : name)
        if (c < 32 || c == 127 || c == ';' || c == '=') return false;
    for (unsigned char c : value)
        if (c < 32 || c == 127 || c == ';') return false;
    return !name.empty() || !prefixed(lower(value.substr(0, 9)));
}

std::optional<int> digits(std::string_view value, unsigned minimum, unsigned maximum) {
    unsigned count = 0;
    int result = 0;
    while (count < value.size() && value[count] >= '0' && value[count] <= '9') {
        if (count >= maximum) return {};
        result = result * 10 + value[count++] - '0';
    }
    if (count < minimum) return {};
    return result;
}

std::optional<int64_t> cookieDate(std::string_view input) {
    std::optional<int> day, month, year;
    int hour = -1, minute = -1, second = -1;
    auto delimiter = [](unsigned char c) {
        return c == 9 || (c >= 0x20 && c <= 0x2f) || (c >= 0x3b && c <= 0x40) ||
               (c >= 0x5b && c <= 0x60) || (c >= 0x7b && c <= 0x7e);
    };
    while (!input.empty()) {
        while (!input.empty() && delimiter(input.front())) input.remove_prefix(1);
        size_t count = 0;
        while (count < input.size() && !delimiter(input[count])) ++count;
        auto token = input.substr(0, count);
        input.remove_prefix(count);
        if (token.empty()) continue;
        auto a = token.find(':'), b = a == token.npos ? a : token.find(':', a + 1);
        if (hour < 0 && a != token.npos && b != token.npos) {
            auto h = digits(token.substr(0, a), 1, 2),
                 m = digits(token.substr(a + 1, b - a - 1), 1, 2),
                 s = digits(token.substr(b + 1), 1, 2);
            if (h && m && s && a <= 2 && b - a - 1 <= 2) {
                hour = *h;
                minute = *m;
                second = *s;
                continue;
            }
        }
        if (!day)
            if (auto n = digits(token, 1, 2)) {
                day = n;
                continue;
            }
        if (!month && token.size() >= 3) {
            auto name = lower(token.substr(0, 3));
            auto index = std::string_view("janfebmaraprmayjunjulaugsepoctnovdec").find(name);
            if (index != std::string_view::npos && index % 3 == 0) {
                month = int(index / 3) + 1;
                continue;
            }
        }
        if (!year) year = digits(token, 2, 4);
    }
    if (!day || !month || !year || hour < 0 || hour > 23 || minute < 0 || minute > 59 ||
        second < 0 || second > 59)
        return {};
    int y = *year, m = *month, d = *day;
    if (y >= 70 && y <= 99) y += 1900;
    else if (y < 70) y += 2000;
    constexpr int days[] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    int max = days[m - 1] + (m == 2 && y % 4 == 0 && (y % 100 != 0 || y % 400 == 0));
    if (y < 1601 || d < 1 || d > max) return {};
    y -= m <= 2;
    int era = y / 400;
    unsigned yo = y - era * 400;
    unsigned doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    int64_t date = int64_t(era) * 146097 + yo * 365 + yo / 4 - yo / 100 + doy - 719468;
    return date * 86400 + hour * 3600 + minute * 60 + second;
}

bool allowedContext(const CookieContext &context) {
    return context.credentials && context.url.valid() &&
           (context.topLevel || sameSite(context.url, context.firstParty));
}

std::optional<Cookie> parseCookie(const CookieContext &context, std::string_view header,
                                  int64_t now) {
    if (!allowedContext(context) || header.size() > 8192 || now < 1 ||
        now > INT64_MAX - 400 * 86400)
        return {};
    for (unsigned char c : header)
        if ((c < 32 && c != '\t') || c == 127) return {};
    auto first = header.find(';');
    auto pair = header.substr(0, first);
    auto equal = pair.find('=');
    Cookie result;
    // Without '=', a nameless cookie: all of it is the value.
    if (equal != pair.npos) result.name = trim(pair.substr(0, equal));
    result.value = trim(equal == pair.npos ? pair : pair.substr(equal + 1));
    if (!cookiePair(result.name, result.value)) return {};
    result.domain = context.url.host;
    auto slash = context.url.path.rfind('/');
    result.path = slash == std::string::npos || !slash ? "/" : context.url.path.substr(0, slash);
    std::optional<int64_t> expires, maxAge;
    bool domainAttribute = false, rootPath = false, partitioned = false;
    while (first != header.npos) {
        header.remove_prefix(first + 1);
        first = header.find(';');
        auto part = trim(header.substr(0, first));
        equal = part.find('=');
        auto name = lower(trim(part.substr(0, equal)));
        auto value = equal == part.npos ? std::string_view() : trim(part.substr(equal + 1));
        if (name == "domain") {
            domainAttribute = true;
            if (value.starts_with('.')) value.remove_prefix(1);
            auto domain = lower(value);
            if (!hostValid(domain) || domain.ends_with('.') || ipAddress(context.url.host) ||
                !domainMatches(context.url.host, domain) || publicSuffix(domain))
                return {};
            result.domain = std::move(domain);
            result.hostOnly = false;
        } else if (name == "path") {
            if (value.starts_with('/')) {
                result.path = value;
                rootPath = value == "/";
            }
        } else if (name == "secure") result.secure = true;
        else if (name == "httponly") result.httpOnly = true;
        else if (name == "partitioned") partitioned = true;
        else if (name == "samesite") {
            auto mode = lower(value);
            result.sameSite = mode == "none"     ? SameSite::None
                              : mode == "strict" ? SameSite::Strict
                                                 : SameSite::Lax;
        } else if (name == "expires") {
            if (auto date = cookieDate(value)) expires = date;
        } else if (name == "max-age" && !value.empty()) {
            bool negative = value.front() == '-';
            if (negative) value.remove_prefix(1);
            if (value.empty() || value.find_first_not_of("0123456789") != value.npos) continue;
            int64_t seconds = 0;
            for (char c : value) seconds = std::min<int64_t>(400 * 86400, seconds * 10 + c - '0');
            maxAge = negative ? 0 : seconds;
        }
    }
    if (result.path.size() > 1024 || partitioned || (context.dom && result.httpOnly) ||
        (result.secure && !context.url.secure()) ||
        (result.sameSite == SameSite::None && !result.secure))
        return {};
    for (unsigned char c : result.path)
        if (c < 32 || c == 127) return {};
    auto prefix = lower(result.name);
    if (prefixed(prefix) && (!result.secure || !context.url.secure())) return {};
    if (prefix.starts_with("__host-") && (domainAttribute || !rootPath)) return {};
    if ((prefix.starts_with("__http-") || prefix.starts_with("__host-http-")) &&
        (!result.httpOnly || context.dom))
        return {};
    // Cross-site responses in embedded contexts cannot set Lax/Strict cookies.
    if (!context.topLevel && !context.sameSite && result.sameSite != SameSite::None) return {};
    if (maxAge) result.expires = *maxAge ? now + *maxAge : 1;
    else if (expires) result.expires = std::max<int64_t>(1, std::min(*expires, now + 400 * 86400));
    return result;
}
}

bool Address::valid() const {
    return (scheme == "http" || scheme == "https") && hostValid(host) && port <= 65535 &&
           !path.empty() && path.front() == '/';
}

std::string Address::origin() const {
    return valid() ? scheme + "://" + host + ":" + std::to_string(port) : std::string();
}

bool publicSuffix(std::string_view host) {
    return hostValid(host) && !ipAddress(host) && suffixLength(host) == host.size();
}

std::string registrableDomain(std::string_view host) {
    if (!hostValid(host) || ipAddress(host)) return std::string(host);
    auto length = suffixLength(host);
    if (length >= host.size()) return std::string(host);
    auto separator = host.rfind('.', host.size() - length - 2);
    return std::string(host.substr(separator == host.npos ? 0 : separator + 1));
}

bool sameSite(const Address &a, const Address &b) {
    return a.valid() && b.valid() && a.scheme == b.scheme &&
           registrableDomain(a.host) == registrableDomain(b.host);
}

// Every page shares the browser profile's database, and the VFS has the pages
// take turns (sdk/runtime/sqlite_vfs.c). A writer gives what it changed a new
// version ("" for cookies, else the origin), so other pages reload only that.
// Session cookies are shared too, tagged with this boot's session, which the
// first page after boot names in the profile's /session: every boot empties it.
// The database pages use lives in /session, in RAM. On the eMMC, littlefs copies
// a file's whole tail for each write inside it, and sites that store as they
// load (YouTube) spent half their load in SQLite's writes. The first page
// after boot copies the durable database's bytes from /data. A copy goes back
// 3 s after the last change, or 30 s after the first unsaved one, by one page
// at a time: the one that changed it, or any open page once SQLite's change
// counter in the working copy's header differs from the one the last copy
// recorded. A thread of the page's own makes it (saveDurable): it reads the
// working copy's bytes under a read lock, RAM to RAM, so that a commit waits
// at most that long, then, with no lock held, while the page goes on, writes
// what changed. The durable copy is the database in 32 KiB pieces, kept in a
// directory as packs, a file for each save holding the pieces it wrote, and
// a manifest naming each piece's pack: a save writes only the pieces whose
// bytes changed, to a new pack, then renames a new manifest over the old one
// and removes the packs it no longer names (writeDurable). The database holds
// what sites keep: Wikipedia's 2 MB module cache was written again for each
// of YouTube's few-byte changes, five seconds of the Nexus 5's eMMC every
// half minute. A power loss or restart loses at most those last seconds,
// unless the page that made a change closed before saving it and no page
// stayed open.
struct Store::Impl {
    enum class Status { Retry, Ready, Broken };
    using Clock = std::chrono::steady_clock;
    using Versions = std::map<std::string, int64_t, std::less<>>;
    std::string path, durable;
    sqlite3 *db = nullptr;
    Status status = Status::Retry;
    bool checked = false, unsaved = false;
    Clock::time_point attempted, refreshed, firstUnsaved, lastChange, retryAt, looked;
    std::chrono::seconds retryDelay{3};
    std::string session;
    std::vector<Cookie> jar;
    int64_t sequence = 0;
    int64_t dataVersion = 0;
    Versions versions;
    // The saving thread, started at the first save, and what it shares with
    // the main thread under saveMutex: a request, then its outcome.
    enum class Saved { Pending, Done, Busy, Failed };
    std::thread saver;
    std::mutex saveMutex;
    std::condition_variable saveWake;
    bool saveRequested = false, saving = false, saverStop = false;
    Saved saveResult = Saved::Pending;
    Clock::time_point saveStarted;

    Impl(std::string file, std::string copy) : path(std::move(file)), durable(std::move(copy)) {
        open();
    }

    ~Impl() {
        if (saver.joinable()) {
            {
                std::lock_guard lock(saveMutex);
                saverStop = true;
            }
            saveWake.notify_one();
            saver.join();
        }
        sqlite3_close(db);
    }

    static int64_t lookup(const Versions &map, std::string_view scope) {
        auto at = map.find(scope);
        return at == map.end() ? 0 : at->second;
    }

    bool exec(const char *sql) { return State::exec(db, sql); }

    bool commit(bool good) { return State::commit(db, good); }

    // Another page holding the database past the busy timeout is temporary.
    bool busy() const {
        int code = sqlite3_extended_errcode(db);
        return (code & 0xff) == SQLITE_BUSY || (code & 0xff) == SQLITE_LOCKED ||
               code == SQLITE_IOERR_LOCK;
    }

    Status failed() const { return busy() ? Status::Retry : Status::Broken; }

    void changed() {
        lastChange = Clock::now();
        if (!unsaved) firstUnsaved = lastChange;
        unsaved = true;
    }

    // SQLite's file change counter in the working copy's header (bytes
    // 24-27), which every commit raises; 0 when it cannot be read. Read
    // without the database's lock, so that it never waits for a saving page.
    uint32_t changes() const {
        unsigned char bytes[4];
        int fd = ::open(path.c_str(), O_RDONLY);
        bool good = fd >= 0 && ::pread(fd, bytes, 4, 24) == 4;
        if (fd >= 0) ::close(fd);
        return good ? uint32_t(bytes[0]) << 24 | uint32_t(bytes[1]) << 16 |
                          uint32_t(bytes[2]) << 8 | bytes[3]
                    : 0;
    }

    // The change counter the last durable copy had, beside the working copy.
    uint32_t saved() const {
        uint32_t value = 0;
        int fd = ::open((path + ".saved").c_str(), O_RDONLY);
        if (fd >= 0) {
            if (::read(fd, &value, sizeof value) != sizeof value) value = 0;
            ::close(fd);
        }
        return value;
    }

    void recordSaved(uint32_t value) const {
        int fd = ::open((path + ".saved").c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0600);
        if (fd < 0) return;
        if (::write(fd, &value, sizeof value) != sizeof value) value = 0;
        ::close(fd);
    }

    // A whole file's bytes, read front to back and added to bytes; at most
    // 8 MiB in all (the database stays under 6 MiB).
    static bool readFile(const std::string &file, std::vector<char> &bytes) {
        int fd = ::open(file.c_str(), O_RDONLY);
        if (fd < 0) return false;
        bool good = true;
        for (;;) {
            size_t at = bytes.size();
            if (at >= 8 * 1024 * 1024) {
                good = false;
                break;
            }
            bytes.resize(at + 65536);
            ssize_t n = ::read(fd, bytes.data() + at, 65536);
            bytes.resize(at + (n > 0 ? size_t(n) : 0));
            if (n <= 0) {
                good = n == 0;
                break;
            }
        }
        ::close(fd);
        return good;
    }

    using Span = std::pair<const char *, size_t>;

    // The file written front to back from spans, then synced and closed. 16 KiB at a
    // time: the kernel's file service runs one call at a time for every page,
    // and on the eMMC a piece takes ~10 ms, as long as anyone's next call
    // waits behind it.
    static bool writeAndClose(int fd, const std::vector<Span> &spans) {
        if (fd < 0) return false;
        bool good = true;
        for (auto [data, size] : spans)
            for (size_t at = 0; good && at < size;) {
                ssize_t n = ::write(fd, data + at, std::min<size_t>(size - at, 16384));
                good = n > 0;
                if (good) at += size_t(n);
            }
        good = good && ::fsync(fd) == 0;
        return ::close(fd) == 0 && good;
    }

    static bool writeFile(const std::string &target, const std::vector<Span> &spans) {
        return writeAndClose(::open(target.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0600), spans);
    }

    // size bytes at offset in fd.
    static bool readAt(int fd, char *data, size_t size, uint32_t offset) {
        for (size_t at = 0; at < size;) {
            ssize_t n = ::pread(fd, data + at, size - at, off_t(offset + at));
            if (n <= 0) return false;
            at += size_t(n);
        }
        return true;
    }

    // The durable copy (see above): a manifest, which only a rename replaces,
    // and the packs it names, one for each save, holding the pieces that save
    // wrote, each pack's file named for its save and never rewritten.
    static constexpr size_t pieceSize = 32 * 1024;
    static constexpr size_t packsKept = 4;
    static constexpr uint32_t manifestMagic = 0x50534f53; // "SOSP"
    static constexpr uint32_t pendingMagic = 0x4a534f53; // "SOSJ"

    struct Piece {
        uint32_t pack, size, offset; // the save that wrote it, where in its pack
        uint64_t hash;
    };

    struct Manifest {
        uint32_t counter = 0, generation = 0; // the copy's change counter; the last save's
        std::vector<Piece> pieces;
    };

    // FNV-1a: a changed piece keeps its old hash by chance once in 2^64.
    static uint64_t hash(const char *data, size_t size) {
        uint64_t value = 0xcbf29ce484222325;
        for (size_t i = 0; i < size; ++i) value = (value ^ uint8_t(data[i])) * 0x100000001b3;
        return value;
    }

    std::string manifestPath() const { return durable + "/manifest"; }

    std::string packPath(uint32_t pack) const { return durable + "/" + std::to_string(pack); }

    // Little-endian words, the manifest's hash of all before it last.
    std::optional<Manifest> readManifest(const std::string &file, bool pending = false) const {
        std::vector<char> bytes;
        // 12 bytes, 24 for each piece, then the hash's 8.
        if (!readFile(file, bytes) || bytes.size() < (pending ? 20u : 44u) ||
            (bytes.size() - 20) % 24)
            return std::nullopt;
        auto word = [&](size_t at) {
            uint64_t value = 0;
            for (unsigned i = 0; i < 8; ++i) value |= uint64_t(uint8_t(bytes[at + i])) << (8 * i);
            return value;
        };
        size_t end = bytes.size() - 8;
        Manifest manifest;
        uint64_t head = word(0);
        manifest.counter = uint32_t(head >> 32);
        manifest.generation = uint32_t(word(8));
        if (uint32_t(head) != (pending ? pendingMagic : manifestMagic) ||
            word(end) != hash(bytes.data(), end) ||
            (end - 12) / 24 > 8 * 1024 * 1024 / pieceSize)
            return std::nullopt;
        for (size_t at = 12; at < end; at += 24) {
            uint64_t sizes = word(at);
            uint32_t size = uint32_t(sizes >> 32);
            uint64_t offset = word(at + 8);
            if (!size || size > pieceSize || (at + 24 < end && size != pieceSize) ||
                offset > 8 * 1024 * 1024 - size)
                return std::nullopt;
            manifest.pieces.push_back({uint32_t(sizes), size, uint32_t(offset), word(at + 16)});
        }
        return manifest;
    }

    std::optional<Manifest> readManifest() const { return readManifest(manifestPath()); }

    bool writeManifest(const Manifest &manifest, const std::string &file, uint32_t magic) const {
        std::vector<char> bytes;
        auto put = [&](uint64_t value, unsigned length) {
            for (unsigned i = 0; i < length; ++i) bytes.push_back(char(value >> (8 * i)));
        };
        put(magic | uint64_t(manifest.counter) << 32, 8);
        put(manifest.generation, 4);
        for (auto &piece : manifest.pieces) {
            put(piece.pack | uint64_t(piece.size) << 32, 8);
            put(piece.offset, 8);
            put(piece.hash, 8);
        }
        put(hash(bytes.data(), bytes.size()), 8);
        // An unrelated file can already be called manifest.part.
        std::string part = durable + "/.sos2-XXXXXX";
        int fd = ::mkstemp(part.data());
        if (fd < 0) return false;
        if (writeAndClose(fd, {{bytes.data(), bytes.size()}}) && !::rename(part.c_str(), file.c_str()))
            return true;
        ::unlink(part.c_str());
        return false;
    }

    bool writeManifest(const Manifest &manifest) const {
        return writeManifest(manifest, manifestPath(), manifestMagic);
    }

    // A pending save records its new pack number and the packs the previous
    // manifest owned. Whichever manifest survived the rename determines
    // which of those files can now be removed, even after a power loss.
    bool finishSave(const Manifest &pending, const Manifest &committed) const {
        std::vector<uint32_t> packs{pending.generation};
        for (auto &piece : pending.pieces)
            if (std::find(packs.begin(), packs.end(), piece.pack) == packs.end())
                packs.push_back(piece.pack);
        for (auto pack : packs) {
            if (std::any_of(committed.pieces.begin(), committed.pieces.end(),
                            [pack](const Piece &piece) { return piece.pack == pack; })) continue;
            if (::unlink(packPath(pack).c_str()) && errno != ENOENT) return false;
        }
        return ::unlink((durable + "/manifest.pending").c_str()) == 0;
    }

    // The working copy's bytes as the durable copy: the pieces that changed
    // go to a new pack, then a manifest naming it replaces the old one. A
    // save that would leave more than packsKept packs in use writes every
    // piece to its pack instead. Retired packs go after the manifest commits.
    // littlefs commits to the directory for
    // each file made, synced or removed, and on the Nexus 5 such a commit
    // took 100 ms among a hundred files: a file for each piece made saving
    // 1.5 MB take 10 s, most of it in commits.
    bool writeDurable(const std::vector<char> &bytes, uint32_t counter) const {
        if (::mkdir(durable.c_str(), 0700) && errno != EEXIST) return false;
        Manifest old;
        if (!::access(manifestPath().c_str(), F_OK)) {
            auto manifest = readManifest();
            if (!manifest) return false;
            old = std::move(*manifest);
        } else if (errno != ENOENT) return false;
        std::string journal = durable + "/manifest.pending";
        if (!::access(journal.c_str(), F_OK)) {
            auto pending = readManifest(journal, true);
            if (!pending || !finishSave(*pending, old)) return false;
        } else if (errno != ENOENT) return false;

        uint32_t generation = old.generation;
        do {
            ++generation;
            if (generation == old.generation) return false;
        } while (!::access(packPath(generation).c_str(), F_OK));
        if (errno != ENOENT) return false;
        Manifest next{counter, generation, {}};
        std::vector<uint32_t> packs;
        for (size_t index = 0, at = 0; at < bytes.size(); ++index, at += pieceSize) {
            Piece piece{next.generation, uint32_t(std::min(pieceSize, bytes.size() - at)), 0, 0};
            piece.hash = hash(bytes.data() + at, piece.size);
            if (index < old.pieces.size() && old.pieces[index].size == piece.size &&
                old.pieces[index].hash == piece.hash)
                piece = old.pieces[index];
            if (std::find(packs.begin(), packs.end(), piece.pack) == packs.end())
                packs.push_back(piece.pack);
            next.pieces.push_back(piece);
        }
        bool whole = packs.size() > packsKept;
        std::vector<Span> written;
        uint32_t offset = 0;
        for (size_t index = 0; index < next.pieces.size(); ++index) {
            auto &piece = next.pieces[index];
            if (!whole && piece.pack != next.generation) continue;
            piece.pack = next.generation;
            piece.offset = offset;
            offset += piece.size;
            written.emplace_back(bytes.data() + index * pieceSize, piece.size);
        }
        // Reserve the new number before recording ownership. A file that
        // Shell creates meanwhile must never become a cleanup candidate.
        auto name = packPath(generation);
        int fd = ::open(name.c_str(), O_WRONLY | O_CREAT | O_EXCL, 0600);
        if (fd < 0) return false;
        Manifest pending = old;
        pending.generation = generation;
        if (!writeManifest(pending, journal, pendingMagic)) {
            ::close(fd);
            ::unlink(name.c_str());
            return false;
        }
        if (!writeAndClose(fd, written)) return false;
        if (!writeManifest(next)) return false;
        return finishSave(pending, next);
    }

    // The durable copy's pieces joined into part, then renamed into place.
    // Pieces whose bytes no longer match the manifest fail the copy.
    Status restore(const std::string &part) {
        std::vector<char> bytes;
        auto manifest = readManifest();
        bool good = manifest.has_value();
        std::map<uint32_t, int> packs;
        for (size_t index = 0; good && index < manifest->pieces.size(); ++index) {
            auto &piece = manifest->pieces[index];
            auto [pack, added] = packs.try_emplace(piece.pack, -1);
            if (added) pack->second = ::open(packPath(piece.pack).c_str(), O_RDONLY);
            size_t at = bytes.size();
            bytes.resize(at + piece.size);
            good = pack->second >= 0 &&
                   readAt(pack->second, bytes.data() + at, piece.size, piece.offset) &&
                   hash(bytes.data() + at, piece.size) == piece.hash;
        }
        for (auto &[pack, fd] : packs)
            if (fd >= 0) ::close(fd);
        if (!good || !writeFile(part, {{bytes.data(), bytes.size()}})) {
            ::unlink(part.c_str());
            return Status::Broken;
        }
        return ::rename(part.c_str(), path.c_str()) ? Status::Retry : Status::Ready;
    }

    // The first page after boot copies the durable database into /session under
    // a lock that ends with its process. A page that finds the copy already
    // there saves it soon if it holds changes the durable copy lacks.
    Status seed() {
        if (!::access(path.c_str(), F_OK)) {
            if (changes() != saved()) changed();
            return Status::Ready;
        }
        bool absent = errno == ENOENT;
        std::string lock = path + ".seed", part = path + ".part";
        if (!absent || sos2_path_lock(lock.c_str(), 1)) return Status::Retry;
        // Another page may have seeded meanwhile. Only a durable database
        // that is surely absent starts an empty one: an empty copy saved back
        // would replace it.
        Status result = Status::Ready;
        if (::access(path.c_str(), F_OK)) {
            if (errno != ENOENT) result = Status::Retry;
            else if (!::access(manifestPath().c_str(), F_OK)) {
                result = restore(part);
                if (result == Status::Ready) recordSaved(changes());
            } else if (errno != ENOENT) result = Status::Retry;
        }
        sos2_path_lock(lock.c_str(), 0);
        return result;
    }

    // Brings the durable copy up to date through the saving thread, when due.
    void save() {
        if (status != Status::Ready) return;
        auto now = Clock::now();
        if (saverBusy(now) || now < retryAt) return;
        if (!unsaved) {
            // Changes another page made and closed without saving.
            if (now - looked < std::chrono::seconds(2)) return;
            looked = now;
            if (uint32_t current = changes(); current && current != saved()) changed();
            return;
        }
        if (now - lastChange < std::chrono::seconds(3) &&
            now - firstUnsaved < std::chrono::seconds(30))
            return;
        if (!saver.joinable()) saver = std::thread([this] { saveLoop(); });
        {
            std::lock_guard lock(saveMutex);
            saveRequested = saving = true;
            saveResult = Saved::Pending;
        }
        saveStarted = now;
        saveWake.notify_one();
    }

    // Whether a save is still running; a finished one's outcome is taken.
    // Changes committed after it started may be missing from its copy, so
    // they stay unsaved, due 30 s from its start at the latest. Failures
    // retry later and later, up to a minute apart.
    bool saverBusy(Clock::time_point now) {
        Saved result;
        {
            std::lock_guard lock(saveMutex);
            if (!saving) return false;
            if (saveResult == Saved::Pending) return true;
            result = saveResult;
            saving = false;
        }
        if (result == Saved::Done) {
            if (lastChange > saveStarted) firstUnsaved = saveStarted;
            else unsaved = false;
            retryDelay = std::chrono::seconds(3);
        } else if (result == Saved::Busy) {
            retryAt = now + std::chrono::seconds(1); // another page is saving
        } else {
            retryAt = now + retryDelay;
            retryDelay = std::min(retryDelay * 2, std::chrono::seconds(60));
        }
        return false;
    }

    // The saving thread: one save per request, on a connection of its own.
    void saveLoop() {
        sqlite3 *reader = nullptr;
        std::unique_lock lock(saveMutex);
        for (;;) {
            saveWake.wait(lock, [&] { return saveRequested || saverStop; });
            if (saverStop) break;
            saveRequested = false;
            lock.unlock();
            Saved result = saveDurable(reader);
            lock.lock();
            saveResult = result;
        }
        lock.unlock();
        sqlite3_close(reader);
    }

    // One save: the working copy's bytes, read inside a read transaction so
    // that no commit changes them meanwhile, then, with no lock held, written
    // as the durable copy (writeDurable), under a lock that ends with its
    // process, so that two pages never write one copy. A copy whose change
    // counter the last one recorded is not written again.
    Saved saveDurable(sqlite3 *&reader) {
        if (!reader) {
            if (sqlite3_open_v2(path.c_str(), &reader, SQLITE_OPEN_READWRITE, nullptr) !=
                SQLITE_OK) {
                sqlite3_close(reader);
                reader = nullptr;
                return Saved::Failed;
            }
            sqlite3_busy_timeout(reader, 5000);
        }
        std::string lock = durable + ".save";
        if (sos2_path_lock(lock.c_str(), 1)) return Saved::Busy;
        std::vector<char> bytes;
        bool good = sqlite3_exec(reader, "BEGIN", nullptr, nullptr, nullptr) == SQLITE_OK;
        if (good) {
            {
                Statement read(reader, "SELECT count(*) FROM sqlite_master");
                good = read.step() == SQLITE_ROW && readFile(path, bytes) && bytes.size() >= 100;
            }
            sqlite3_exec(reader, "COMMIT", nullptr, nullptr, nullptr);
        }
        if (good) {
            auto byte = [&](size_t at) { return uint32_t(uint8_t(bytes[at])); };
            uint32_t counter = byte(24) << 24 | byte(25) << 16 | byte(26) << 8 | byte(27);
            if (!counter || counter != saved()) {
                good = writeDurable(bytes, counter);
                if (good) recordSaved(counter);
            }
        }
        sos2_path_lock(lock.c_str(), 0);
        return good ? Saved::Done : Saved::Failed;
    }

    void open() {
        attempted = Clock::now();
        if (!db) {
            if (auto seeded = seed(); seeded != Status::Ready) {
                status = seeded;
                return;
            }
            if (sqlite3_open_v2(path.c_str(), &db, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE,
                                nullptr) != SQLITE_OK) {
                sqlite3_close(db);
                db = nullptr;
                status = Status::Broken;
                return;
            }
            configure(db);
        }
        status = initialize();
        // Load everything: dataVersion 0 never matches.
        if (status == Status::Ready && !read() && status == Status::Ready) status = Status::Retry;
    }

    // Check and create under the same write lock: another page can have
    // initialized the database while this one waited for it.
    bool openSchema() {
        auto stamp = readStamp(db);
        if (!stamp) return false;
        if (*stamp == ourStamp) return hasTables(db);
        if (*stamp != std::pair<int64_t, int64_t>()) return false;
        {
            Statement tables(db, "SELECT count(*) FROM sqlite_master");
            if (tables.step() != SQLITE_ROW || tables.number(0)) return false;
        }
        if (!exec(
                "CREATE TABLE local_items(origin TEXT NOT NULL,key BLOB NOT NULL,value BLOB NOT NULL,ordinal INTEGER NOT NULL,PRIMARY KEY(origin,key));"
                "CREATE TABLE cookies(name TEXT NOT NULL,value TEXT NOT NULL,domain TEXT NOT NULL,path TEXT NOT NULL,host_only INTEGER NOT NULL,secure INTEGER NOT NULL,http_only INTEGER NOT NULL,same_site INTEGER NOT NULL,expires INTEGER NOT NULL,created INTEGER NOT NULL,session TEXT NOT NULL,PRIMARY KEY(name,domain,path));"
                "CREATE TABLE versions(version INTEGER PRIMARY KEY AUTOINCREMENT,scope TEXT NOT NULL UNIQUE);"
                // The Cache API's caches and their records (web_cachestorage.cpp).
                // A deleted cache loses its name; its records go once the
                // process that deleted it no longer uses it, or at the next
                // boot. A record is found by its URL without the query (key),
                // then by its URL and what the Vary header of its response
                // makes it depend on (vary). Its request, response and body
                // are in /data/caches/<id>, so the database holds only that.
                "CREATE TABLE caches(id INTEGER PRIMARY KEY AUTOINCREMENT,partition TEXT NOT NULL,name BLOB,UNIQUE(partition,name));"
                "CREATE TABLE cache_records(id INTEGER PRIMARY KEY AUTOINCREMENT,cache INTEGER NOT NULL,key TEXT NOT NULL,url TEXT NOT NULL,vary BLOB,size INTEGER NOT NULL);"
                "CREATE INDEX cache_records_key ON cache_records(cache,key);"
                // The locks pages hold on files of the origin private file
                // system (web_filesystem.cpp), each owner named by its
                // process's temporary directory.
                "CREATE TABLE file_locks(path TEXT NOT NULL,owner TEXT NOT NULL,exclusive INTEGER NOT NULL,PRIMARY KEY(path,owner));"))
            return false;
        return exec(("PRAGMA application_id=" + std::to_string(ourStamp.first) +
                     ";PRAGMA user_version=" + std::to_string(ourStamp.second))
                        .c_str());
    }

    Status initialize() {
        if (!exec("PRAGMA trusted_schema=OFF;PRAGMA temp_store=MEMORY;")) return failed();
        if (!checked) {
            Statement check(db, "PRAGMA quick_check");
            if (check.step() != SQLITE_ROW) return failed();
            if (check.text(0) != "ok") return Status::Broken;
            checked = true;
        }
        // A rollback journal still keeps a page that stops mid-write from
        // breaking the database; syncs would only cost turns in RAM. 6 MiB
        // leaves /session room for the copies littlefs makes while rewriting it.
        // The cache holds all of it: Store::set's quota sums read every item,
        // and through SQLite's default cache, 500 pages, they read an origin
        // past 1 MB from /session on every write (34 ms a write at 800 items).
        if (!exec("PRAGMA journal_mode=DELETE;PRAGMA synchronous=OFF;PRAGMA max_page_count=1536;"
                  "PRAGMA cache_size=1536;") ||
            !exec("BEGIN IMMEDIATE"))
            return failed();
        // An origin without items needs no version: a page that saw one
        // reloads, and AUTOINCREMENT never hands that version out again.
        if (!openSchema() ||
            !exec("DELETE FROM versions WHERE scope<>'' AND scope NOT IN (SELECT origin FROM local_items);")) {
            auto result = failed();
            exec("ROLLBACK");
            return result;
        }
        if (!joinSession()) {
            exec("ROLLBACK");
            return Status::Retry;
        }
        if (!commit(true)) return failed();
        return Status::Ready;
    }

    // Inside the write transaction, so exactly one page starts the session.
    bool joinSession() {
        static constexpr const char *file = "/session/id";
        char id[33] = {};
        int fd = ::open(file, O_RDONLY);
        if (fd >= 0) {
            bool valid = ::read(fd, id, 32) == 32 && std::strspn(id, "0123456789abcdef") == 32;
            ::close(fd);
            if (valid) {
                session = id;
                return true;
            }
            ::unlink(file); // Left by a page that stopped while starting a session.
        } else if (errno != ENOENT) return false;
        unsigned char bytes[16];
        if (getentropy(bytes, sizeof(bytes))) return false;
        for (unsigned i = 0; i < sizeof(bytes); ++i) std::snprintf(id + 2 * i, 3, "%02x", bytes[i]);
        fd = ::open(file, O_WRONLY | O_CREAT | O_EXCL, 0600);
        if (fd < 0) return false;
        bool written = ::write(fd, id, 32) == 32;
        // No page of an earlier boot is left: its file locks go, and so do
        // the caches deleted while it used them (the first change to the
        // caches removes their files, web_cachestorage.cpp).
        if (::close(fd) || !written ||
            !exec("DELETE FROM cookies WHERE expires=0;DELETE FROM file_locks;"
                  "DELETE FROM cache_records WHERE cache IN "
                  "(SELECT id FROM caches WHERE name IS NULL);"
                  "DELETE FROM caches WHERE name IS NULL;"
                  "INSERT OR REPLACE INTO versions(scope) VALUES('');")) {
            ::unlink(file);
            return false;
        }
        session = id;
        return true;
    }

    bool available() {
        if (status == Status::Retry && Clock::now() - attempted >= std::chrono::seconds(1)) open();
        return status == Status::Ready;
    }

    bool loadCookies() {
        Statement cookies(
            db,
            "SELECT name,value,domain,path,host_only,secure,http_only,same_site,expires,created FROM cookies WHERE expires<>0 OR session=?");
        cookies.text(1, session);
        std::vector<Cookie> loaded;
        int64_t latest = 0;
        size_t bytes = 0;
        int result;
        while ((result = cookies.step()) == SQLITE_ROW) {
            Cookie c;
            c.name = cookies.text(0);
            c.value = cookies.text(1);
            c.domain = cookies.text(2);
            c.path = cookies.text(3);
            c.hostOnly = cookies.number(4);
            c.secure = cookies.number(5);
            c.httpOnly = cookies.number(6);
            auto mode = cookies.number(7);
            c.sameSite = SameSite(mode);
            c.expires = cookies.number(8);
            c.created = cookies.number(9);
            if (!cookiePair(c.name, c.value) || !hostValid(c.domain) ||
                (!c.hostOnly && (publicSuffix(c.domain) || ipAddress(c.domain))) ||
                c.path.empty() || c.path.front() != '/' || c.path.size() > 1024 || mode < 0 ||
                mode > 2 || c.expires < 0 || c.created < 0 || c.created == INT64_MAX)
                return false;
            bytes += c.size();
            if (loaded.size() >= 1024 || bytes > 2 * 1024 * 1024) return false;
            latest = std::max(latest, c.created);
            loaded.push_back(std::move(c));
        }
        if (result != SQLITE_DONE) return false;
        jar = std::move(loaded);
        sequence = std::max(sequence, latest);
        return true;
    }

    // PRAGMA data_version changes when another connection, here another page,
    // commits; 0 if it cannot be read.
    int64_t currentVersion() {
        Statement version(db, "PRAGMA data_version");
        return version.step() == SQLITE_ROW ? version.number(0) : 0;
    }

    // Catches up with what other pages committed. A busy database leaves
    // everything as it was, for the next call; invalid cookies break the store.
    bool catchUp() {
        auto current = currentVersion();
        if (!current) return false;
        if (current == dataVersion) return true;
        Versions next;
        {
            Statement rows(db, "SELECT scope,version FROM versions");
            int result;
            while ((result = rows.step()) == SQLITE_ROW) next.emplace(rows.text(0), rows.number(1));
            if (result != SQLITE_DONE) return false;
        }
        if (lookup(next, "") != lookup(versions, "") && !loadCookies()) {
            if (!busy()) status = Status::Broken;
            return false;
        }
        versions = std::move(next);
        dataVersion = current;
        return true;
    }

    // One read transaction takes the lock once and sees one state.
    bool read() { return exec("BEGIN") && commit(catchUp()); }

    // Reads look at most every 250 ms, so loops over cookies or keys stay cheap.
    void refresh(bool force) {
        if (!available()) return;
        auto now = Clock::now();
        if (!force && now - refreshed < std::chrono::milliseconds(250)) return;
        refreshed = now;
        read();
    }

    // Runs change in one write transaction and gives scope a new version.
    // This page's version follows only if it was current.
    template <class Change> bool transact(std::string_view scope, Change &&change) {
        if (!available() || !exec("BEGIN IMMEDIATE")) return false;
        int64_t previous = 0, next = 0;
        bool good = change();
        if (good) {
            Statement old(db, "SELECT version FROM versions WHERE scope=?");
            old.text(1, scope);
            int result = old.step();
            previous = result == SQLITE_ROW ? old.number(0) : 0;
            Statement put(db, "INSERT OR REPLACE INTO versions(scope) VALUES(?)");
            put.text(1, scope);
            good = (result == SQLITE_ROW || result == SQLITE_DONE) && put.step() == SQLITE_DONE;
            next = sqlite3_last_insert_rowid(db);
        }
        if (!commit(good)) return false;
        changed();
        if (lookup(versions, scope) == previous)
            versions.insert_or_assign(std::string(scope), next);
        return true;
    }

    bool erase(const Cookie &c) {
        Statement statement(db, "DELETE FROM cookies WHERE name=? AND domain=? AND path=?");
        statement.text(1, c.name);
        statement.text(2, c.domain);
        statement.text(3, c.path);
        return statement.step() == SQLITE_DONE;
    }

    bool put(const Cookie &c) {
        Statement statement(db, "INSERT OR REPLACE INTO cookies VALUES(?,?,?,?,?,?,?,?,?,?,?)");
        statement.text(1, c.name);
        statement.text(2, c.value);
        statement.text(3, c.domain);
        statement.text(4, c.path);
        statement.number(5, c.hostOnly);
        statement.number(6, c.secure);
        statement.number(7, c.httpOnly);
        statement.number(8, int(c.sameSite));
        statement.number(9, c.expires);
        statement.number(10, c.created);
        statement.text(11, c.expires ? std::string_view() : session);
        return statement.step() == SQLITE_DONE;
    }

    // Writes the difference between the jar and next.
    bool saveCookies(const std::vector<Cookie> &next) {
        for (const auto &old : jar)
            if (std::none_of(next.begin(), next.end(),
                             [&](const Cookie &c) { return old.identity(c); }) &&
                !erase(old))
                return false;
        for (const auto &c : next)
            if (std::find(jar.begin(), jar.end(), c) == jar.end() && !put(c)) return false;
        return true;
    }
};

Store::Store(const std::string &path, const std::string &durable)
    : impl(std::make_unique<Impl>(path, durable)) { }

Store::~Store() = default;

bool Store::available() { return impl->available(); }

void Store::save() { impl->save(); }

int64_t Store::version(std::string_view origin, Look look) {
    if (look != Look::Cached) impl->refresh(look == Look::Now);
    return Impl::lookup(impl->versions, origin);
}

bool Store::read(const std::string &origin, Items &output) {
    output.clear();
    if (!available() || !originValid(origin)) return false;
    Statement statement(impl->db,
                        "SELECT key,value FROM local_items WHERE origin=? ORDER BY ordinal");
    statement.text(1, origin);
    size_t bytes = 0;
    int result;
    while ((result = statement.step()) == SQLITE_ROW) {
        int keyBytes = sqlite3_column_bytes(statement.value, 0),
            valueBytes = sqlite3_column_bytes(statement.value, 1);
        bytes += keyBytes + valueBytes;
        if (keyBytes % 2 || valueBytes % 2 || bytes > originQuota || output.size() >= 4096) {
            output.clear();
            return false;
        }
        output.emplace_back(statement.blob(0), statement.blob(1));
    }
    if (result != SQLITE_DONE) output.clear();
    return result == SQLITE_DONE;
}

bool Store::set(const std::string &origin, const std::u16string &key, const std::u16string &value) {
    if (!originValid(origin) || key.size() > originQuota / 2 ||
        value.size() > originQuota / 2 - key.size())
        return false;
    return impl->transact(origin, [&] {
        Statement old(
            impl->db,
            "SELECT length(key)+length(value),ordinal FROM local_items WHERE origin=? AND key=?");
        old.text(1, origin);
        old.blob(2, key);
        int result = old.step();
        bool found = result == SQLITE_ROW;
        int64_t oldBytes = found ? old.number(0) : 0, ordinal = found ? old.number(1) : 0;
        Statement own(
            impl->db,
            "SELECT coalesce(sum(length(key)+length(value)),0),count(*),coalesce(max(ordinal),0) FROM local_items WHERE origin=?");
        own.text(1, origin);
        Statement total(
            impl->db,
            "SELECT coalesce(sum(length(key)+length(value)),0),count(*),count(DISTINCT origin) FROM local_items");
        if (!(found || result == SQLITE_DONE) || own.step() != SQLITE_ROW ||
            total.step() != SQLITE_ROW)
            return false;
        int64_t size = (key.size() + value.size()) * 2;
        if (own.number(0) - oldBytes + size > int64_t(originQuota) ||
            total.number(0) - oldBytes + size > int64_t(profileQuota) ||
            (!found && (own.number(2) == INT64_MAX || own.number(1) >= 4096 ||
                        total.number(1) >= 32768 || (!own.number(1) && total.number(2) >= 256))))
            return false;
        if (!found) ordinal = own.number(2) + 1;
        Statement put(impl->db, "INSERT OR REPLACE INTO local_items VALUES(?,?,?,?)");
        put.text(1, origin);
        put.blob(2, key);
        put.blob(3, value);
        put.number(4, ordinal);
        return put.step() == SQLITE_DONE;
    });
}

bool Store::remove(const std::string &origin, const std::u16string &key) {
    if (!originValid(origin)) return false;
    return impl->transact(origin, [&] {
        Statement statement(impl->db, "DELETE FROM local_items WHERE origin=? AND key=?");
        statement.text(1, origin);
        statement.blob(2, key);
        return statement.step() == SQLITE_DONE;
    });
}

bool Store::clear(const std::string &origin) {
    if (!originValid(origin)) return false;
    return impl->transact(origin, [&] {
        Statement statement(impl->db, "DELETE FROM local_items WHERE origin=?");
        statement.text(1, origin);
        return statement.step() == SQLITE_DONE;
    });
}

bool Store::setCookie(const CookieContext &context, std::string_view header, int64_t now) {
    auto parsed = parseCookie(context, header, now);
    if (!parsed) return false;
    const Cookie &c = *parsed;
    std::vector<Cookie> next;
    // The jar is current inside the write transaction, so the limits hold
    // whichever pages write at the same time.
    bool written = impl->transact("", [&] {
        if (!impl->catchUp() || impl->sequence >= INT64_MAX - 1) return false;
        next = impl->jar;
        std::erase_if(next, [&](const Cookie &old) { return old.expires && old.expires <= now; });
        for (const auto &old : next) {
            if (context.dom && old.httpOnly && c.identity(old)) return false;
            if (!context.url.secure() && old.secure && c.name == old.name &&
                (domainMatches(c.domain, old.domain) || domainMatches(old.domain, c.domain)) &&
                (pathMatches(c.path, old.path) || pathMatches(old.path, c.path)))
                return false;
        }
        auto at = std::find_if(next.begin(), next.end(),
                               [&](const Cookie &old) { return c.identity(old); });
        Cookie added = c;
        added.created = at == next.end() ? impl->sequence + 1 : at->created;
        if (at != next.end()) next.erase(at);
        if (!added.expires || added.expires > now) next.push_back(added);
        auto site = registrableDomain(c.domain);
        // RFC 6265bis 5.7: evict non-secure cookies before secure cookies,
        // oldest first within each priority tier.
        auto evictFrom = [&](std::string_view targetSite) {
            auto candidate = next.end();
            for (auto it = next.begin(); it != next.end(); ++it) {
                if (!targetSite.empty() && registrableDomain(it->domain) != targetSite) continue;
                if (candidate == next.end() || (!it->secure && candidate->secure) ||
                    (it->secure == candidate->secure && it->created < candidate->created))
                    candidate = it;
            }
            return candidate;
        };
        while (std::count_if(next.begin(), next.end(), [&](const Cookie &item) {
                   return registrableDomain(item.domain) == site;
               }) > 180)
            next.erase(evictFrom(site));
        size_t size = 0;
        for (const auto &item : next) size += item.size();
        while (next.size() > 1024 || size > 2 * 1024 * 1024) {
            bool byBytes = size > 2 * 1024 * 1024;
            std::map<std::string, size_t> usage;
            for (const auto &item : next)
                usage[registrableDomain(item.domain)] += byBytes ? item.size() : 1;
            std::string heaviest;
            size_t highest = 0;
            for (const auto &[domain, weight] : usage)
                if (weight > highest) {
                    highest = weight;
                    heaviest = domain;
                }
            auto victim = evictFrom(heaviest);
            size -= victim->size();
            next.erase(victim);
        }
        return impl->saveCookies(next);
    });
    if (!written) return false;
    for (const auto &item : next) impl->sequence = std::max(impl->sequence, item.created);
    impl->jar = std::move(next);
    return true;
}

bool Store::clearCookies(std::string_view site) {
    std::vector<Cookie> next;
    bool written = impl->transact("", [&] {
        if (!impl->catchUp()) return false;
        next = impl->jar;
        std::erase_if(next, [&](const Cookie &c) { return registrableDomain(c.domain) == site; });
        return impl->saveCookies(next);
    });
    if (written) impl->jar = std::move(next);
    return written;
}

std::string Store::cookies(const CookieContext &context, int64_t now) {
    impl->refresh(false);
    if (!available() || !allowedContext(context)) return {};
    bool same = context.sameSite && sameSite(context.url, context.firstParty);
    std::vector<const Cookie *> matching;
    for (const auto &c : impl->jar) {
        // Without wall time (now<1) expiry is unknown, and parseCookie already
        // drops every Set-Cookie including deletions: send session cookies only.
        if ((c.expires && (now < 1 || c.expires <= now)) ||
            (c.secure && (!context.url.secure() || !context.includeSecure)) ||
            (context.dom && c.httpOnly))
            continue;
        if ((c.hostOnly ? context.url.host != c.domain
                        : !domainMatches(context.url.host, c.domain)) ||
            !pathMatches(context.url.path, c.path))
            continue;
        if (!context.dom && !same &&
            (c.sameSite == SameSite::Strict ||
             (c.sameSite == SameSite::Lax && !(context.topLevel && context.safeMethod))))
            continue;
        matching.push_back(&c);
    }
    std::sort(matching.begin(), matching.end(), [](const Cookie *a, const Cookie *b) {
        return a->path.size() != b->path.size() ? a->path.size() > b->path.size()
                                                : a->created < b->created;
    });
    std::string result;
    for (auto *cookie : matching) {
        if (result.size() + cookie->name.size() + cookie->value.size() + 3 > 16 * 1024) break;
        if (!result.empty()) result += "; ";
        if (!cookie->name.empty()) {
            result += cookie->name;
            result += '=';
        }
        result += cookie->value;
    }
    return result;
}

sqlite3 *connect(const std::string &path) {
    sqlite3 *db = nullptr;
    if (sqlite3_open_v2(path.c_str(), &db, SQLITE_OPEN_READWRITE, nullptr) != SQLITE_OK) {
        sqlite3_close(db);
        return nullptr;
    }
    configure(db);
    // As Store::Impl::initialize, but a database that no Store stamped yet
    // is left to the Store, which creates its tables.
    if (exec(db, "PRAGMA trusted_schema=OFF;PRAGMA temp_store=MEMORY;"
                 "PRAGMA synchronous=OFF;PRAGMA max_page_count=1536;") &&
        readStamp(db) == ourStamp && hasTables(db))
        return db;
    sqlite3_close(db);
    return nullptr;
}

int64_t storedBytes(sqlite3 *db, std::string_view origin, std::string_view partition) {
    Statement items(db, "SELECT coalesce(sum(length(key)+length(value)),0) FROM local_items "
                        "WHERE origin=?");
    items.text(1, origin);
    int64_t records = cacheBytes(db, partition);
    if (items.step() != SQLITE_ROW || records < 0) return -1;
    return items.number(0) + records;
}

int64_t cacheBytes(sqlite3 *db, std::string_view partition) {
    Statement records(db, "SELECT coalesce(sum(size),0) FROM cache_records WHERE cache IN "
                          "(SELECT id FROM caches WHERE partition=?)");
    records.text(1, partition);
    return records.step() == SQLITE_ROW ? records.number(0) : -1;
}
}
