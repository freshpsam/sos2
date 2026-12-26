#pragma once
#include <charconv>
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace SOS2::HTTP {
using Headers = std::vector<std::pair<std::string, std::string>>;
// A response body, decoded: modern sites ship scripts past 8 MiB.
constexpr size_t maximumBody = 32 * 1024 * 1024;
constexpr size_t maximumHeaders = 32 * 1024;

struct Request {
    bool tls = true;
    std::string host, target = "/", method = "GET";
    unsigned port = 443;
    Headers headers;
    std::vector<uint8_t> body;
    // The most it may take, and the longest it may wait for its answer, which
    // a long poll or a model's reply holds back for minutes.
    unsigned timeoutMs = 120000, stallMs = 120000;
};

// The request's Host header and HTTP/2 :authority: the port only when it is
// not the scheme's own, as the URL has it (RFC 9110 4.2.3).
inline std::string authority(const Request &request) {
    if (request.port == (request.tls ? 443u : 80u)) return request.host;
    return request.host + ":" + std::to_string(request.port);
}

struct Response {
    unsigned status = 0;
    std::string reason;
    Headers headers;
    bool http2 = false;
    std::vector<uint8_t> body;
    std::string header(std::string_view) const;
    // The length its headers give the body as delivered, or -1: that of one
    // that comes compressed is another, and some have none.
    int64_t length() const;
};

// Incremental, bounded HTTP/1 response framing. No sockets or browser policy.
class Parser {
public:
    explicit Parser(bool head = false) : head(head) { }

    void feed(const uint8_t *, size_t);
    void eof();

    bool complete() const { return state == Done; }

    bool headersReady() const { return finalHeaders; }

    const std::string &error() const { return failure; }

    Response response;
    // The connection can take another request after this response.
    bool persistent = false;

private:
    enum State {
        HeadersState,
        Fixed,
        UntilClose,
        ChunkSize,
        ChunkBody,
        ChunkEnd,
        Trailers,
        Done,
        Failed
    } state = HeadersState;

    bool head;
    bool finalHeaders = false;
    size_t remaining = 0, metadata = 0, receivedBody = 0;
    unsigned interim = 0;
    std::string pending, failure;
    void fail(const char *);
    void headers();
    void append(const uint8_t *, size_t);
};

// Use on one thread per process (the network thread for Fetch).
// poll never waits for a socket.
class Client {
public:
    explicit Client(Request);
    ~Client();
    Client(const Client &) = delete;
    Client &operator=(const Client &) = delete;
    void poll();
    bool done() const;
    bool headersReady() const;
    std::vector<uint8_t> takeData();
    const std::string &error() const;
    Response &response();

private:
    struct Impl;
    std::unique_ptr<Impl> impl;
};

struct FetchState;

// A request run on the browser's network thread, which owns every Client,
// socket, TLS session and HTTP/2 connection: it reads, decrypts and decodes
// while the main thread runs WebCore, which would otherwise leave the
// sockets unread through every long script or layout, until the kernel's
// TCP window closed. The main thread takes the progress with poll(); the
// rest reads what that took. Destroying a Fetch cancels its request.
class Fetch {
public:
    explicit Fetch(Request);
    ~Fetch();
    Fetch(const Fetch &) = delete;
    Fetch &operator=(const Fetch &) = delete;
    void poll();

    // Finished, with every decoded byte taken (an error reports itself first).
    bool done() const { return finished && data.empty(); }

    bool headersReady() const { return headers; }

    std::vector<uint8_t> takeData() { return std::exchange(data, {}); }

    const std::string &error() const { return failure; }

    Response &response() { return result; }

private:
    std::shared_ptr<FetchState> state;
    bool headers = false, finished = false;
    Response result;
    std::vector<uint8_t> data;
    std::string failure;
};

struct StreamState;

// A connection its owner speaks on from the first byte, such as a WebSocket's
// (RFC 6455). The network thread owns it as it owns a Fetch's: it connects,
// with TLS offering HTTP/1.1 alone (the protocol an upgrade starts in), sends
// what write() queued, and keeps what arrives for poll(), as much as a Fetch
// keeps. It calls changed, on its own thread, whenever poll() would find more:
// the connection made, bytes received or sent, the end or an error. It calls
// it holding the lock every Stream call takes, so changed must not call the
// Stream back, and never once the Stream is destroyed. Destroying a Stream
// drops the connection, after the bytes written before close() have gone.
class Stream {
public:
    Stream(std::string host, unsigned port, bool tls, void (*changed)());
    ~Stream();
    Stream(const Stream &) = delete;
    Stream &operator=(const Stream &) = delete;
    void write(std::span<const uint8_t>);
    // Ends the connection once every byte written has been sent.
    void close();
    void poll();

    bool connected() const { return open; }

    // The peer ended the connection, and every byte before its end is taken.
    bool ended() const { return finished && data.empty(); }

    std::vector<uint8_t> takeData() { return std::exchange(data, {}); }

    // How many of the bytes written the connection has sent.
    uint64_t sent() const { return sentBytes; }

    const std::string &error() const { return failure; }

private:
    std::shared_ptr<StreamState> state;
    bool open = false, finished = false;
    std::vector<uint8_t> data;
    uint64_t sentBytes = 0;
    std::string failure;
};

std::string lower(std::string_view);
// A field value without the spaces and tabs around it.
std::string_view trim(std::string_view);
// The trimmed items of a comma-separated field value, empty ones included.
std::vector<std::string_view> items(std::string_view);
// Whether it is a token (RFC 9110 5.6.2), as methods and field names are.
bool token(std::string_view);
// Whether it holds a control character other than a tab.
bool controls(std::string_view);
// Reads a number that is all of text.
template <typename T> bool number(std::string_view text, T &value, int base = 10) {
    auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), value, base);
    return error == std::errc() && end == text.data() + text.size();
}
// The values of the fields of a lower-case name, the fields' case aside,
// joined with ", ", empty values included (Fetch's combined value).
std::string combinedHeader(const Headers &, std::string_view name);
// Whether a Content-Encoding, in lower case, is one that Client decodes. A
// body under any other name goes on as it came, as in other browsers: servers
// write character sets, transfer codings and "none" there.
bool compressed(std::string_view coding);
}
