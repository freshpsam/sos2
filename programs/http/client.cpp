#include "client.h"
#include "http2.h"
#include "tls.h"
#include <mbedtls/x509_crt.h>
#include <brotli/decode.h>
#include <sos2.h>
#include <zlib.h>
#include <algorithm>
#include <array>
#include <cerrno>
#include <condition_variable>
#include <cstring>
#include <ctime>
#include <mutex>
#include <optional>
#include <thread>

namespace {
uint64_t milliseconds() { return mbedtls_ms_time(); }

struct TLS {
    // Requests offer HTTP/2 and HTTP/1.1. Streams offer HTTP/1.1 alone: they
    // start with an upgrade, as a WebSocket's handshake (RFC 6455 4.1), which
    // an HTTP/2 connection would not take.
    mbedtls_ssl_config config, streamConfig;
    bool ready = tls_configure(&config, true) && tls_configure(&streamConfig, false);
};

TLS &tls() {
    static TLS instance;
    return instance;
}

// Moves from's bytes to the end of to.
void append(std::vector<uint8_t> &to, std::vector<uint8_t> &from) {
    if (to.empty()) to = std::move(from);
    else to.insert(to.end(), from.begin(), from.end());
    from.clear();
}

// A header value may hold any byte but NUL, CR and LF (Fetch's header value),
// tabs, control characters and bytes past ASCII included.
bool validValue(std::string_view text) {
    return text.find_first_of(std::string_view("\0\r\n", 3)) == std::string_view::npos;
}

// Neither spaces nor control characters.
bool visible(std::string_view text) {
    return std::ranges::none_of(text, [](unsigned char c) { return c <= ' ' || c == 127; });
}

// A host name or IPv4 address, and a port, a connection may be opened to.
bool validAddress(const SOS2::HTTP::Request &request) {
    return !request.host.empty() && request.host.size() <= USER_NET_HOST_MAX &&
           visible(request.host) && request.host.find_first_of("/:@[]\\") == std::string::npos &&
           request.port && request.port <= 65535;
}

// The fields that belong to the connection, or that the client sets itself.
bool managed(std::string_view name) {
    static constexpr std::string_view names[] = {
        "accept-encoding",     "connection",       "content-length", "expect",
        "host",                "keep-alive",       "te",             "trailer",
        "proxy-authorization", "proxy-connection", "upgrade",        "transfer-encoding"};
    return std::ranges::find(names, name) != std::end(names);
}
}

namespace SOS2::HTTP {
struct CertificateDates {
    mbedtls_x509_time from, to;

    bool valid() const {
        return !mbedtls_x509_time_is_future(&from) && !mbedtls_x509_time_is_past(&to);
    }
};

// Those of a verified chain: it has some, and none is out of date.
static bool valid(const std::vector<CertificateDates> &certificates) {
    return !certificates.empty() && std::ranges::all_of(certificates, &CertificateDates::valid);
}

// A moment by both clocks. SOS2 sets the wall clock from the network: what was
// verified before it jumped no longer counts.
struct Moment {
    uint64_t monotonic = milliseconds();
    time_t wall = time(nullptr);

    uint64_t age() const { return milliseconds() - monotonic; }

    bool steady() const {
        auto drift = int64_t(time(nullptr)) - wall - int64_t(age() / 1000);
        return drift >= -2 && drift <= 2;
    }
};

struct Connection {
    std::string host;
    unsigned port;
    bool tls;
    int handle = -1;
    mbedtls_ssl_context ssl;
    uint64_t idle = 0; // since when, by milliseconds()
    Moment connected;  // its handshake done
    // When a cached session was offered: the time of its original full
    // verification, so re-saved sessions keep the one-minute limit from it.
    std::optional<Moment> authenticated;
    // Those the server's certificate was verified by, itself and the root
    // included. It may send others, some long expired, that take no part.
    std::vector<CertificateDates> certificates;
    std::unique_ptr<HTTP2Session> h2;
    std::vector<uint8_t> h2Output;
    size_t h2Sent = 0;

    explicit Connection(const Request &request)
        : host(request.host), port(request.port), tls(request.tls) {
        mbedtls_ssl_init(&ssl);
    }

    ~Connection() {
        if (handle >= 0) sos2_net_close(handle);
        mbedtls_ssl_free(&ssl);
    }

    bool serves(const Request &request) const {
        return tls == request.tls && port == request.port && host == request.host;
    }

    bool reusable() const {
        user_net_status status{};
        if (handle < 0 || sos2_net_status(handle, &status) || status.state != USER_NET_CONNECTED ||
            (status.flags & USER_NET_READ_EOF))
            return false;
        if (tls && (!valid(certificates) || !connected.steady())) return false;
        return h2 ? h2->acceptsRequests()
                  : !status.readable && (!tls || !mbedtls_ssl_get_bytes_avail(&ssl));
    }

    // mbedTLS's callback for each certificate of the chain it verified. There
    // is none for a session resumed, which keeps those it was saved with.
    static int verified(void *context, mbedtls_x509_crt *certificate, int, uint32_t *) {
        auto &c = *static_cast<Connection *>(context);
        // The server took no session, but proved itself again.
        if (std::exchange(c.authenticated, std::nullopt)) c.certificates.clear();
        c.certificates.push_back({certificate->valid_from, certificate->valid_to});
        return 0;
    }

    // Sets TLS up on a new connection: verified against the root store, with
    // the host's name for SNI, and a fresh cached session offered. Returns why
    // it cannot be, or null.
    const char *startTLS(const mbedtls_ssl_config &);
    // Opens the socket, then follows it until it is connected. True once it
    // is; failure says why it cannot be.
    bool connect(const char *&failure);
    // Runs the TLS handshake, then checks the server's certificates. True once
    // done; failure says why it failed.
    bool handshake(const char *&failure);
    // Writes or reads up to size bytes, through TLS or not: the bytes moved,
    // MBEDTLS_ERR_SSL_WANT_READ or _WANT_WRITE while the socket waits, or an
    // error (a read's 0 or close_notify is the peer's end). A session ticket
    // that comes meanwhile is kept.
    int write(const uint8_t *data, size_t size);
    int read(uint8_t *data, size_t size);
    void pollHTTP2();
};

struct Session {
    std::string host;
    unsigned port;
    Moment verified;
    mbedtls_ssl_session session;
    std::vector<CertificateDates> certificates;

    explicit Session(const Connection &c)
        : host(c.host), port(c.port), certificates(c.certificates) {
        mbedtls_ssl_session_init(&session);
    }

    ~Session() { mbedtls_ssl_session_free(&session); }
};

// Short-lived, single-use, in-memory tickets. They never cross page profiles,
// hosts or ports, and clock changes/certificate expiry invalidate them.
static std::vector<std::unique_ptr<Session>> sessions;

static void saveSession(const Connection &c) {
    if (c.certificates.empty() || mbedtls_ssl_get_verify_result(&c.ssl)) return;
    auto entry = std::make_unique<Session>(c);
    // A resumed connection was not freshly verified. Age its sessions from the
    // original verification, so resumption cannot extend the lifetime forever.
    if (c.authenticated) entry->verified = *c.authenticated;
    if (mbedtls_ssl_get_session(&c.ssl, &entry->session)) return;
    std::erase_if(sessions, [&](auto &old) { return old->host == c.host && old->port == c.port; });
    if (sessions.size() == 4) sessions.erase(sessions.begin());
    sessions.push_back(std::move(entry));
}

int Connection::write(const uint8_t *data, size_t size) {
    for (;;) {
        int result = tls ? mbedtls_ssl_write(&ssl, data, size) : tls_send(&handle, data, size);
        if (result != MBEDTLS_ERR_SSL_RECEIVED_NEW_SESSION_TICKET) return result;
        saveSession(*this);
    }
}

int Connection::read(uint8_t *data, size_t size) {
    for (;;) {
        int result = tls ? mbedtls_ssl_read(&ssl, data, size) : tls_receive(&handle, data, size);
        if (result != MBEDTLS_ERR_SSL_RECEIVED_NEW_SESSION_TICKET) return result;
        saveSession(*this);
    }
}

static void resumeSession(Connection &c) {
    std::erase_if(sessions, [](auto &entry) {
        return entry->verified.age() > 60000 || !entry->verified.steady() ||
               !valid(entry->certificates);
    });
    auto at = std::ranges::find_if(
        sessions, [&](auto &entry) { return entry->host == c.host && entry->port == c.port; });
    if (at == sessions.end()) return;
    if (!mbedtls_ssl_set_session(&c.ssl, &(*at)->session)) {
        c.certificates = (*at)->certificates;
        c.authenticated = (*at)->verified;
    }
    sessions.erase(at);
}

// The network thread's, and private to this profile. Six active requests plus
// two idle connections fit the kernel's eight-socket limit without unbounded
// pools.
static std::vector<std::shared_ptr<Connection>> idleConnections;
// Weak references let active HTTP/2 loads share a connection without retaining
// extra idle sockets beyond the same two-entry limit used by HTTP/1.1.
static std::vector<std::weak_ptr<Connection>> activeHTTP2;

// From the network thread's loop: an idle page must not keep kernel sockets
// beyond the 15 s idle limit just because it starts no new request. Age-only
// and at most once per second, so it adds no syscalls to an idle loop.
static void closeIdleConnections() {
    static uint64_t checked = 0;
    uint64_t now = milliseconds();
    if (now - checked < 1000) return;
    checked = now;
    std::erase_if(idleConnections, [&](auto &c) { return now - c->idle > 15000; });
}

static std::shared_ptr<Connection> takeConnection(const Request &request) {
    std::erase_if(idleConnections, [now = milliseconds()](auto &c) {
        return now - c->idle > 15000 || !c->reusable();
    });
    std::erase_if(activeHTTP2, [](auto &weak) { return weak.expired(); });
    for (auto &weak : activeHTTP2)
        if (auto c = weak.lock(); c && c->serves(request) && c->reusable()) return c;
    // Prefer the most recently used socket. Round-robin reuse needlessly keeps
    // old sockets alive and increases exposure to server idle timeouts.
    for (auto at = idleConnections.end(); at != idleConnections.begin();)
        if ((*--at)->serves(request)) {
            auto result = std::move(*at);
            idleConnections.erase(at);
            return result;
        }
    return nullptr;
}

const char *Connection::startTLS(const mbedtls_ssl_config &config) {
    // An unset RTC cannot silently turn certificate date checking off.
    if (time(nullptr) < 1735689600 || !::tls().ready)
        return "HTTPS needs a valid clock and trusted root store";
    // SNI and the certificate check take a fully qualified name without its
    // trailing dot (RFC 6066 section 3).
    auto name = host;
    if (name.ends_with('.')) name.pop_back();
    if (mbedtls_ssl_setup(&ssl, &config) || mbedtls_ssl_set_hostname(&ssl, name.c_str()))
        return "Unable to initialize verified TLS";
    mbedtls_ssl_set_bio(&ssl, &handle, tls_send, tls_receive, nullptr);
    mbedtls_ssl_set_verify(&ssl, verified, this);
    resumeSession(*this);
    return nullptr;
}

// The kernel divides a bounded socket table between pages: when this page is
// over its share or the table is full, our idle keep-alive sockets are
// released and the socket opens on a later call, within the caller's time
// limit, rather than failing.
bool Connection::connect(const char *&failure) {
    if (handle < 0) {
        handle = sos2_net_open(host.c_str(), port);
        if (handle == -EAGAIN || handle == -ENOMEM || handle == -EMFILE) {
            idleConnections.clear();
            return false;
        }
        if (handle < 0) {
            failure = "Network connection unavailable";
            return false;
        }
    }
    user_net_status status{};
    if (sos2_net_status(handle, &status) || status.state == USER_NET_FAILED) {
        failure = "Connection or DNS lookup failed";
        return false;
    }
    return status.state == USER_NET_CONNECTED;
}

bool Connection::handshake(const char *&failure) {
    // Several TLS states only advance internal bookkeeping. Making each wait
    // for a rendered frame can exceed a server's handshake timeout while a
    // complex page is laying out. Still bound work per visit.
    for (unsigned budget = 0; budget < 4 && !mbedtls_ssl_is_handshake_over(&ssl); ++budget) {
        int result = mbedtls_ssl_handshake_step(&ssl);
        if (tls_waiting(result)) return false;
        if (result == MBEDTLS_ERR_SSL_RECEIVED_NEW_SESSION_TICKET) {
            saveSession(*this);
            continue;
        }
        if (result) {
            failure = "TLS handshake or certificate verification failed";
            return false;
        }
    }
    if (!mbedtls_ssl_is_handshake_over(&ssl)) return false;
    if (mbedtls_ssl_get_verify_result(&ssl)) {
        failure = "TLS certificate verification failed";
        return false;
    }
    if (!valid(certificates)) {
        failure = "TLS certificate validity unavailable or expired";
        return false;
    }
    if (mbedtls_ssl_get_version_number(&ssl) == MBEDTLS_SSL_VERSION_TLS1_2) saveSession(*this);
    connected = {};
    return true;
}

void Connection::pollHTTP2() {
    // Keep TLS retries on the identical output buffer, and service reads even
    // when writes are blocked: peer WINDOW_UPDATE frames unblock uploads.
    for (unsigned budget = 0; budget < 4; ++budget) {
        if (h2Output.empty()) {
            h2Output = h2->output();
            h2Sent = 0;
        }
        if (h2Output.empty()) break;
        size_t size = std::min<size_t>(4096, h2Output.size() - h2Sent);
        int result = write(h2Output.data() + h2Sent, size);
        if (tls_waiting(result)) break;
        if (result <= 0) {
            h2->fail("HTTP/2 TLS send failed");
            return;
        }
        h2Sent += result;
        if (h2Sent == h2Output.size()) h2Output.clear();
    }
    for (unsigned budget = 0; budget < 8; ++budget) {
        std::array<uint8_t, 16384> bytes; // a whole TLS record
        int result = read(bytes.data(), bytes.size());
        if (tls_waiting(result)) return;
        if (result <= 0) {
            h2->fail("HTTP/2 TLS connection ended");
            return;
        }
        h2->receive(std::span<const uint8_t>(bytes.data(), result));
    }
}

// The longest a request may stand still while it connects and is sent.
constexpr unsigned connectMs = 30000;

struct Client::Impl {
    Request request;
    Parser parser;
    std::shared_ptr<Connection> connection;
    std::shared_ptr<HTTP2Stream> h2Stream;
    uint64_t h2Activity = 0;

    enum State { Connecting, Handshake, Sending, Receiving, Finished, Failed } state = Connecting;

    uint64_t started = milliseconds(), progress = started;
    size_t sent = 0;
    std::vector<uint8_t> outgoing;
    std::vector<uint8_t> decoded;
    size_t decodedBytes = 0;
    // The body's decoder for its coding: zlib's for gzip and deflate, or
    // brotli's for br. encodedBytes counts what it has taken.
    z_stream inflater{};
    BrotliDecoderState *brotli = nullptr;
    size_t encodedBytes = 0;
    bool encodingReady = false, inflateActive = false, streamEnded = false, gzip = false;
    // Bytes after the compressed data are discarded, and all that follow them.
    bool discarding = false;
    bool reused = false, retried = false, retrySafe = false;
    std::string failure;

    explicit Impl(Request value) : request(std::move(value)), parser(request.method == "HEAD") {
        retrySafe = (request.method == "GET" || request.method == "HEAD") && request.body.empty();
        if (!validAddress(request) || !request.target.starts_with('/') ||
            request.target.size() > 8192 || !visible(request.target) || !token(request.method) ||
            request.method == "CONNECT" || request.method == "TRACE" ||
            request.body.size() > maximumBody) {
            fail("Unsupported or invalid HTTP request");
            return;
        }
        std::string wire = request.method + " " + request.target +
                           " HTTP/1.1\r\nHost: " + authority(request) + "\r\n";
        Headers sent;
        auto add = [&](const std::string &name, const std::string &value) {
            wire += name + ": " + value + "\r\n";
            sent.emplace_back(name, value);
        };
        // The codings decode() takes. Brotli only over TLS, as browsers offer
        // it: some plain-HTTP proxies would mangle it.
        add("Accept-Encoding", request.tls ? "gzip, deflate, br" : "gzip, deflate");
        for (auto &[name, value] : request.headers) {
            if (!token(name) || !validValue(value)) {
                fail("Invalid HTTP request header");
                return;
            }
            if (!managed(lower(name))) add(name, value);
        }
        if (wire.size() > maximumHeaders) {
            fail("Request headers exceed limit");
            return;
        }
        if (!request.body.empty() || request.method == "POST" || request.method == "PUT" ||
            request.method == "PATCH")
            add("Content-Length", std::to_string(request.body.size()));
        wire += "\r\n";
        request.headers = std::move(sent);
        outgoing.assign(wire.begin(), wire.end());
        outgoing.insert(outgoing.end(), request.body.begin(), request.body.end());
        connection = takeConnection(request);
        if (connection) {
            reused = true;
            if (connection->h2) beginHTTP2();
            else state = Sending;
            return;
        }
        connect();
    }

    Response &response() { return h2Stream ? h2Stream->response : parser.response; }

    bool headersReady() const { return h2Stream ? h2Stream->headersReady : parser.headersReady(); }

    bool complete() const { return h2Stream ? h2Stream->complete : parser.complete(); }

    void beginHTTP2() {
        h2Stream = connection->h2->submit(request);
        state = Receiving;
    }

    // Its socket opens from poll(), within the request's progress timeout.
    void connect() {
        connection = std::make_shared<Connection>(request);
        if (request.tls)
            if (auto *failure = connection->startTLS(tls().config)) fail(failure);
    }

    ~Impl() {
        close();
        if (inflateActive) inflateEnd(&inflater);
        if (brotli) BrotliDecoderDestroyInstance(brotli);
    }

    void fail(const char *why) {
        failure = why;
        state = Failed;
        close();
    }

    void close() {
        if (connection && h2Stream) connection->h2->cancel(h2Stream);
        connection.reset();
    }

    bool retry(bool unprocessedHTTP2 = false) {
        // A server can close an idle keep-alive socket between the status check
        // and write. Retry once, before any response: for bodyless GET/HEAD, or
        // for any request an HTTP/2 server left unprocessed (RFC 9113 8.7).
        if (retried || headersReady() || (!unprocessedHTTP2 && (!reused || !retrySafe)))
            return false;
        retried = true;
        reused = false;
        close();
        sent = 0;
        parser = Parser(request.method == "HEAD");
        // submit() moved the body into the stream. Over HTTP/1.1, outgoing
        // still holds it.
        if (h2Stream) request.body = std::move(h2Stream->upload);
        h2Stream.reset();
        h2Activity = 0;
        state = Connecting;
        progress = milliseconds();
        connect();
        return true;
    }

    void finish() {
        if ((h2Stream || parser.persistent) && connection->reusable()) {
            std::erase(idleConnections, connection);
            if (idleConnections.size() == 2) idleConnections.erase(idleConnections.begin());
            connection->idle = milliseconds();
            idleConnections.push_back(std::move(connection));
        } else close();
        outgoing.clear();
        state = Finished;
    }

    // Decodes what came. True if no more is to be read now: the request ended,
    // or WebCore has yet to take what it holds.
    bool drained() {
        bool more = decode();
        return state == Finished || state == Failed || decoded.size() >= 65536 ||
               (!parser.response.body.empty() && !more);
    }

    // Decodes what the body holds. True while it keeps a lone byte until the
    // next one comes, so reading must go on: two tell zlib data from raw
    // DEFLATE, or another gzip member from other bytes.
    bool decode() {
        if (!headersReady() || state == Failed) return false;
        auto &input = response().body;
        if (!encodingReady) {
            auto encoding = lower(response().header("content-encoding"));
            bool hasBody =
                request.method != "HEAD" && response().status != 204 && response().status != 304;
            if (hasBody && compressed(encoding)) {
                // x-gzip is gzip (RFC 9110 8.4.1.3).
                gzip = encoding == "gzip" || encoding == "x-gzip";
                if (encoding == "br")
                    brotli = BrotliDecoderCreateInstance(nullptr, nullptr, nullptr);
                else {
                    // deflate means zlib data (RFC 9110 8.4.1.2), but some
                    // servers send raw DEFLATE, which other browsers take too.
                    // The zlib header, two bytes, tells them apart.
                    if (!gzip && input.size() < 2 && !complete()) return true;
                    bool zlib = input.size() >= 2 && (input[0] & 0x0f) == 8 && input[0] >> 4 <= 7 &&
                                (input[0] << 8 | input[1]) % 31 == 0;
                    inflateActive = inflateInit2(&inflater, gzip ? 31 : zlib ? 15 : -15) == Z_OK;
                }
                if (!inflateActive && !brotli) {
                    fail("Unable to initialize decompression");
                    return false;
                }
            }
            encodingReady = true;
        }
        if (!inflateActive && !brotli) {
            // As the decoding path below: while WebCore is behind, an HTTP/2
            // stream's bytes stay unconsumed, so its window, not this
            // buffer, holds the server back.
            if (h2Stream && !complete() && decoded.size() >= 256 * 1024) return false;
            decodedBytes += input.size();
            if (h2Stream) connection->h2->consume(h2Stream, input.size());
            decoded.insert(decoded.end(), input.begin(), input.end());
            input.clear();
            if (complete()) finish();
            return false;
        }
        // A gzip representation may contain consecutive gzip members. A
        // later member can start in this buffer or arrive on a later poll.
        if (streamEnded && gzip && !discarding && !input.empty()) {
            if (input.size() < 2 && !complete()) return true;
            if (input.size() >= 2 && input[0] == 0x1f && input[1] == 0x8b) {
                if (inflateReset(&inflater) != Z_OK) {
                    fail("Unable to initialize decompression");
                    return false;
                }
                streamEnded = false;
            }
        }
        // Other bytes after the compressed data, such as a stray newline, are
        // discarded as other browsers do, with all that follows them.
        if (streamEnded && !input.empty()) {
            discarding = true;
            if (h2Stream) connection->h2->consume(h2Stream, input.size());
            input.clear();
        }
        // Bound both output storage and CPU work per poll, including compressed
        // bombs. Keep encoded input until its output has been drained by WebCore.
        const uint8_t *next = input.data();
        size_t available = input.size();
        // An HTTP/2 stream may hold its window, so decode a good piece of it.
        const size_t output = h2Stream ? 256 * 1024 : 65536, steps = h2Stream ? 16 : 4;
        // Room for the pass's output at once, not in doublings: takeData()
        // leaves nothing behind. Four times the input covers most text.
        decoded.reserve(std::min(output, decoded.size() + 4 * input.size()));
        for (unsigned budget = 0; !streamEnded && decoded.size() < output && budget < steps;
             ++budget) {
            std::array<uint8_t, 16384> buffer;
            uint8_t *out = buffer.data();
            size_t room = std::min(buffer.size(), output - decoded.size());
            auto before = available;
            auto result = step(next, available, out, room);
            size_t count = out - buffer.data();
            if (count > maximumBody - decodedBytes) {
                fail("Decoded HTTP body exceeds resource limit");
                return false;
            }
            decodedBytes += count;
            decoded.insert(decoded.end(), buffer.data(), out);
            if (result == Step::End) streamEnded = true;
            else if (result == Step::Invalid) {
                fail("Invalid compressed response");
                return false;
            } else if (before == available && !count) {
                if (complete()) {
                    // An empty encoded body (e.g. a redirect with Content-Length: 0)
                    // is an empty response, not a truncated stream.
                    if (!encodedBytes && input.empty()) {
                        streamEnded = true;
                        break;
                    }
                    fail("Truncated compressed response");
                    return false;
                }
                break;
            }
        }
        size_t consumed = input.size() - available;
        encodedBytes += consumed;
        if (h2Stream) connection->h2->consume(h2Stream, consumed);
        input.erase(input.begin(), input.begin() + consumed);
        if (complete() && streamEnded && input.empty()) finish();
        return false;
    }

    enum class Step { More, End, Invalid };

    // One call of the body's decoder: it takes from next and writes to out,
    // moving both on.
    Step step(const uint8_t *&next, size_t &available, uint8_t *&out, size_t &room) {
        if (brotli) {
            auto result =
                BrotliDecoderDecompressStream(brotli, &available, &next, &room, &out, nullptr);
            if (result == BROTLI_DECODER_RESULT_SUCCESS) return Step::End;
            return result == BROTLI_DECODER_RESULT_ERROR ? Step::Invalid : Step::More;
        }
        inflater.next_in = const_cast<uint8_t *>(next);
        inflater.avail_in = available;
        inflater.next_out = out;
        inflater.avail_out = room;
        int result = inflate(&inflater, complete() ? Z_FINISH : Z_NO_FLUSH);
        next = inflater.next_in;
        available = inflater.avail_in;
        out = inflater.next_out;
        room = inflater.avail_out;
        if (result == Z_STREAM_END) return Step::End;
        return result == Z_OK || result == Z_BUF_ERROR ? Step::More : Step::Invalid;
    }

    void poll() {
        if (state == Finished || state == Failed) return;
        auto now = milliseconds();
        // Bytes still waiting for WebCore hold the response back on purpose,
        // so that wait is not the server stalling.
        if (!decoded.empty()) progress = now;
        if (now - started > request.timeoutMs ||
            now - progress > (state < Receiving ? connectMs : request.stallMs)) {
            fail("Network request timed out");
            return;
        }
        if (h2Stream) {
            connection->pollHTTP2();
            if (h2Activity != h2Stream->activity) {
                h2Activity = h2Stream->activity;
                progress = now;
            }
            if (!h2Stream->error.empty()) {
                if ((h2Stream->retryable || h2Stream->lost) && retry(h2Stream->retryable)) return;
                fail(h2Stream->error.c_str());
                return;
            }
            decode();
            return;
        }
        if (state == Receiving && drained()) return;
        if (state == Connecting) {
            const char *failure = nullptr;
            if (!connection->connect(failure)) {
                if (failure) fail(failure);
                return;
            }
            progress = now;
            state = request.tls ? Handshake : Sending;
        }
        if (state == Handshake) {
            const char *failure = nullptr;
            if (!connection->handshake(failure)) {
                if (failure) fail(failure);
                return;
            }
            progress = now;
            state = Sending;
            const char *protocol = mbedtls_ssl_get_alpn_protocol(&connection->ssl);
            if (protocol && !strcmp(protocol, "h2")) {
                connection->h2 = std::make_unique<HTTP2Session>();
                activeHTTP2.push_back(connection);
                beginHTTP2();
                return;
            }
        }
        // Bound each visit even on an always-readable socket.
        for (unsigned budget = 0; budget < 4; ++budget) {
            if (state == Sending) {
                request.body.clear();
                size_t count = std::min<size_t>(outgoing.size() - sent, 4096);
                int result = connection->write(outgoing.data() + sent, count);
                if (tls_waiting(result)) return;
                if (result <= 0) {
                    if (!retry()) fail("HTTP send failed");
                    return;
                }
                sent += result;
                progress = now;
                if (sent == outgoing.size()) state = Receiving;
            } else if (state == Receiving) {
                std::array<uint8_t, 4096> buffer;
                int result = connection->read(buffer.data(), buffer.size());
                if (tls_waiting(result)) return;
                // mbedtls reports a TLS peer's end without close_notify as 0.
                // Many servers end so; as in other browsers, that ends a body
                // the connection's close delimits, and the parser still fails
                // one shorter than its length or chunks say.
                if (result == MBEDTLS_ERR_SSL_PEER_CLOSE_NOTIFY || !result) {
                    if (!parser.headersReady() && retry()) return;
                    parser.eof();
                } else if (result < 0) {
                    if (retry()) return;
                    fail(request.tls ? "TLS receive failed" : "HTTP receive failed");
                    return;
                } else {
                    parser.feed(buffer.data(), result);
                    progress = now;
                }
                if (!parser.error().empty()) {
                    fail(parser.error().c_str());
                    return;
                }
                if (drained()) return;
            } else return;
        }
    }
};

Client::Client(Request request) : impl(std::make_unique<Impl>(std::move(request))) { }

Client::~Client() = default;

void Client::poll() { impl->poll(); }

bool Client::done() const { return impl->state == Impl::Finished || impl->state == Impl::Failed; }

bool Client::headersReady() const { return impl->headersReady(); }

std::vector<uint8_t> Client::takeData() { return std::exchange(impl->decoded, {}); }

const std::string &Client::error() const { return impl->failure; }

Response &Client::response() { return impl->response(); }

// Work on the network thread: a Fetch's request or a Stream's connection,
// shared with its owner under network.mutex.
struct Task {
    virtual ~Task() = default;
    // One pass: returns whether anything moved, and sets finished once the
    // task is over.
    virtual bool advance(bool &finished) = 0;
    // Its sockets go on the network thread, whoever drops the task last.
    virtual void release() = 0;

    // Its owner let it go, and nothing is left to do.
    virtual bool abandoned() const { return cancelled; }

    // It waits for its peer alone.
    virtual bool quiet() const { return false; }

    bool cancelled = false;
};

// A Fetch's request and progress; the network thread alone touches client.
struct FetchState final : Task {
    Request request;
    std::unique_ptr<Client> client;
    bool headersReady = false, done = false;
    Response response;
    std::vector<uint8_t> data;
    std::string error;

    bool advance(bool &finished) final;

    void release() final { client.reset(); }
};

// A Stream's connection and progress; the network thread alone touches
// connection and the members after it.
struct StreamState final : Task {
    StreamState(Request request, void (*changed)())
        : request(std::move(request)), changed(changed) { }

    Request request;
    void (*const changed)();
    std::vector<uint8_t> output, input;
    uint64_t sent = 0, submitted = 0;
    bool closing = false, connected = false, ended = false;
    std::string error;

    std::unique_ptr<Connection> connection;

    enum { Connecting, Handshake, Open } phase = Connecting;

    // The bytes being sent, taken from output once the last are: TLS retries
    // a write with the bytes it was first given.
    std::vector<uint8_t> sending;
    size_t offset = 0;
    uint64_t written = 0, closed = 0;
    bool idle = false;

    bool advance(bool &finished) final;

    void release() final { connection.reset(); }

    // What was written before close() still goes.
    bool abandoned() const final { return cancelled && !closing; }

    bool quiet() const final { return idle; }
};

namespace {
// Decoded bytes a request may hold for the main thread before the network
// thread stops reading it: a big script arrives whole while the main thread
// is busy, and backpressure (HTTP/2 windows, TCP) still applies beyond.
constexpr size_t fetchBuffer = 4 * 1024 * 1024;

// Never destroyed: the thread runs until the process ends, and a joinable
// std::thread destroyed at exit would terminate the process.
struct Network {
    std::mutex mutex;
    std::condition_variable wake;
    std::vector<std::shared_ptr<Task>> added;
    // Work came since the thread's last pass began: a task, or bytes for a
    // stream to send.
    bool woken = false;
    std::thread thread;
} &network = *new Network;

// Tells the network thread there is work, under network.mutex.
void wakeNetwork() {
    network.woken = true;
    network.wake.notify_one();
}

// The network thread: runs its tasks until none made progress, then waits
// 2 ms (SOS2 cannot wait for a socket), or until a task comes when it has
// none. While its streams only wait for their peers it waits 8 ms, the page
// loop's own longest sleep (programs/browser/main.cpp): a WebSocket can stay open for
// hours. New work ends a wait at once.
void networkLoop() {
    std::vector<std::shared_ptr<Task>> active;
    bool idle = false, quiet = false;
    for (;;) {
        {
            std::unique_lock lock(network.mutex);
            if (active.empty() && network.added.empty())
                network.wake.wait_for(lock, std::chrono::seconds(1));
            else if (idle && !network.woken)
                network.wake.wait_for(lock, std::chrono::milliseconds(quiet ? 8 : 2));
            network.woken = false;
            for (auto &task : network.added) active.push_back(std::move(task));
            network.added.clear();
            // Its sockets go here, on this thread, whoever drops the task last.
            std::erase_if(active, [](auto &task) {
                bool abandoned = task->abandoned();
                if (abandoned) task->release();
                return abandoned;
            });
        }
        closeIdleConnections();
        idle = true;
        quiet = true;
        for (auto at = active.begin(); at != active.end();) {
            bool finished = false;
            idle = !(*at)->advance(finished) && idle;
            if (finished) {
                (*at)->release();
                at = active.erase(at);
            } else {
                quiet = quiet && (*at)->quiet();
                ++at;
            }
        }
    }
}

// Hands a task to the network thread, which the first starts.
void start(std::shared_ptr<Task> task) {
    std::lock_guard lock(network.mutex);
    if (!network.thread.joinable()) network.thread = std::thread(networkLoop);
    network.added.push_back(std::move(task));
    wakeNetwork();
}
}

// One pass over a request: its client polled, then its progress published.
bool FetchState::advance(bool &finished) {
    if (!client) client = std::make_unique<Client>(std::move(request));
    client->poll();
    std::lock_guard lock(network.mutex);
    bool moved = false;
    if (!headersReady && client->headersReady()) {
        auto &source = client->response();
        response = {source.status, source.reason, source.headers, source.http2, {}};
        headersReady = moved = true;
    }
    if (!client->error().empty()) {
        error = client->error();
        done = finished = true;
        return true;
    }
    if (headersReady && data.size() < fetchBuffer) {
        auto chunk = client->takeData();
        if (!chunk.empty()) {
            append(data, chunk);
            moved = true;
        }
        // Every decoded byte has moved: done() follows takeData() at once.
        if (client->done()) done = finished = moved = true;
    }
    return moved;
}

// One pass over a stream: its connection made, then sends and receipts, each
// bounded as a request's, then its progress published. Received bytes wait
// for the owner up to fetchBuffer, after which TCP holds the peer back.
bool StreamState::advance(bool &finished) {
    bool closeWanted, more, failed;
    size_t room;
    {
        std::lock_guard lock(network.mutex);
        failed = !error.empty();
        if (!failed && offset == sending.size() && !output.empty()) {
            sending = std::exchange(output, {});
            offset = 0;
        }
        closeWanted = closing;
        more = !output.empty();
        room = fetchBuffer - std::min(fetchBuffer, input.size());
    }
    if (failed) {
        finished = true;
        return false;
    }
    const char *failure = nullptr;
    bool moved = false, eof = false;
    if (!connection) {
        connection = std::make_unique<Connection>(request);
        if (!validAddress(request)) failure = "Unsupported or invalid network address";
        else if (request.tls) failure = connection->startTLS(tls().streamConfig);
    }
    if (!failure && phase == Connecting && connection->connect(failure)) {
        phase = request.tls ? Handshake : Open;
        moved = true;
    }
    if (!failure && phase == Handshake && connection->handshake(failure)) {
        phase = Open;
        moved = true;
    }
    for (unsigned budget = 0; !failure && phase == Open && offset < sending.size() && budget < 4;
         ++budget) {
        size_t count = std::min<size_t>(sending.size() - offset, 4096);
        int result = connection->write(sending.data() + offset, count);
        if (tls_waiting(result)) break;
        if (result <= 0) failure = "Network connection lost while sending";
        else {
            offset += result;
            written += result;
            moved = true;
        }
    }
    std::vector<uint8_t> received;
    for (unsigned budget = 0;
         !failure && !eof && phase == Open && !closeWanted && received.size() < room && budget < 8;
         ++budget) {
        // Up to a whole TLS record, read where it is kept.
        size_t at = received.size(), size = std::min<size_t>(16384, room - at);
        received.resize(at + size);
        int result = connection->read(received.data() + at, size);
        received.resize(at + std::max(result, 0));
        if (tls_waiting(result)) break;
        // mbedtls reports a TLS peer's end without close_notify as 0.
        if (!result || result == MBEDTLS_ERR_SSL_PEER_CLOSE_NOTIFY) eof = true;
        else if (result < 0) failure = "Network connection lost";
    }
    // Once every byte written has gone, TLS says the stream ends (close_notify)
    // and the socket closes. A peer that takes none for 5 s is not waited for.
    if (closeWanted && !closed) closed = milliseconds();
    if (!failure && closeWanted && (phase != Open || (offset == sending.size() && !more))) {
        int result = phase == Open && request.tls ? mbedtls_ssl_close_notify(&connection->ssl) : 0;
        finished = !tls_waiting(result);
    }
    if (closeWanted && milliseconds() - closed > 5000) finished = true;
    idle = phase == Open && offset == sending.size() && !more && !closeWanted;
    std::lock_guard lock(network.mutex);
    bool news = false;
    if (phase == Open && !connected) connected = news = true;
    if (!received.empty()) {
        append(input, received);
        news = true;
    }
    if (sent != written) {
        sent = written;
        news = true;
    }
    if (failure) {
        if (error.empty()) error = failure;
        news = finished = true;
    } else if (eof) ended = news = finished = true;
    // Under the lock: a Stream's destructor, which takes it, ends the calls.
    if (news && !cancelled) changed();
    return moved || news;
}

Fetch::Fetch(Request request) : state(std::make_shared<FetchState>()) {
    state->request = std::move(request);
    start(state);
}

// The client goes with the network thread's next pass: it owns the sockets.
Fetch::~Fetch() {
    std::lock_guard lock(network.mutex);
    state->cancelled = true;
}

void Fetch::poll() {
    std::lock_guard lock(network.mutex);
    if (!headers && state->headersReady) {
        result = std::move(state->response);
        headers = true;
    }
    if (headers) append(data, state->data);
    if (failure.empty()) failure = state->error;
    finished = state->done;
}

Stream::Stream(std::string host, unsigned port, bool tls, void (*changed)()) {
    Request request;
    request.host = std::move(host);
    request.port = port;
    request.tls = tls;
    state = std::make_shared<StreamState>(std::move(request), changed);
    start(state);
}

// As a Fetch's client, the connection goes with the network thread's next
// pass, or once closed.
Stream::~Stream() {
    std::lock_guard lock(network.mutex);
    state->cancelled = true;
}

void Stream::write(std::span<const uint8_t> bytes) {
    constexpr size_t maximumOutput = 16 * 1024 * 1024;
    std::lock_guard lock(network.mutex);
    uint64_t pending = state->submitted - state->sent;
    if (bytes.size() > maximumOutput || pending > maximumOutput - bytes.size()) {
        if (state->error.empty()) state->error = "Stream send buffer limit exceeded";
        state->closing = true;
        state->changed();
        wakeNetwork();
        return;
    }
    state->output.insert(state->output.end(), bytes.begin(), bytes.end());
    state->submitted += bytes.size();
    wakeNetwork();
}

void Stream::close() {
    std::lock_guard lock(network.mutex);
    state->closing = true;
    wakeNetwork();
}

void Stream::poll() {
    std::lock_guard lock(network.mutex);
    open = state->connected;
    append(data, state->input);
    sentBytes = state->sent;
    if (failure.empty()) failure = state->error;
    finished = state->ended;
}
}
