#include "config.h"
#include "http_client.h"
#include "web_content.h"
#include "web_storage.h"
#include <WebCore/FormData.h>
#include <WebCore/DNS.h>
#include <WebCore/HTTPHeaderNames.h>
#include <WebCore/HTTPParsers.h>
#include <WebCore/HTTPStatusCodes.h>
#include <WebCore/MIMESniffer.h>
#include <WebCore/NetworkLoadMetrics.h>
#include <WebCore/NetworkingContext.h>
#include <WebCore/PageConfiguration.h>
#include <WebCore/ResourceHandle.h>
#include <WebCore/SecurityOrigin.h>
#include "platform/network/ResourceHandleInternal.h"
#include "platform/WebCorePersistentCoders.h"
#include <WebCore/ResourceHandleClient.h>
#include <WebCore/ResourceError.h>
#include <WebCore/ResourceResponse.h>
#include <WebCore/SharedBuffer.h>
#include <WebCore/SocketProvider.h>
#include <WebCore/ThreadableWebSocketChannel.h>
#include <WebCore/Timer.h>
#include <WebCore/WebSocketChannelClient.h>
#include <WebCore/WebTransportSession.h>
#include <wtf/ASCIICType.h>
#include <wtf/CompletionHandler.h>
#include <wtf/RunLoop.h>
#include <wtf/text/CString.h>
#include <wtf/text/ParsingUtilities.h>
#include <wtf/persistence/PersistentEncoder.h>
#include <wtf/persistence/PersistentDecoder.h>
#include <memory>
#include <unordered_map>
#include <algorithm>
#include <cmath>
#include <span>
#include <string_view>
#include <time.h>

namespace WebCore {
namespace {
class NetworkLoad;
std::unordered_map<ResourceHandle *, std::shared_ptr<NetworkLoad>> loads;
unsigned activeLoads = 0;

bool allowed(const URL &url) {
    // A fully qualified name, with one trailing dot, is the same host.
    auto host = url.host();
    if (host.endsWith('.')) host = host.left(host.length() - 1);
    return url.isValid() && url.protocolIsInHTTPFamily() && url.user().isEmpty() &&
           url.password().isEmpty() && !host.endsWithIgnoringASCIICase(".sos2.local"_s) &&
           url.string().length() <= 8192 && portAllowed(url) && !isIPAddressDisallowed(url);
}

std::string text(const String &value) {
    auto utf8 = value.utf8();
    return {utf8.data(), utf8.length()};
}

// Header bytes as text: UTF-8, else Latin-1, never null (fromUTF8 gives null
// for bytes that are not UTF-8, which would read as a missing header).
String headerText(const std::string &value) { return String::fromUTF8WithLatin1Fallback(value); }

// Location with its bytes past ASCII escaped, as other browsers resolve it:
// UTF-8 comes out the same, and other bytes stay those bytes.
String locationText(const std::string &location) {
    std::string escaped;
    escaped.reserve(location.size());
    for (unsigned char c : location) {
        if (c < 0x80) {
            escaped += (char)c;
            continue;
        }
        escaped += '%';
        escaped += upperNibbleToASCIIHexDigit(c);
        escaped += lowerNibbleToASCIIHexDigit(c);
    }
    return String::fromUTF8(escaped);
}

// Fetch's limit, which WebCore keeps for the loads it drives
// (SubresourceLoader); a synchronous load follows them here.
constexpr unsigned maximumRedirects = 20;
// The most a load takes.
constexpr Seconds loadTimeout = 120_s;

// The request as the transport sends it, or why it cannot be sent. Blob parts
// of a body are read from the page's blobs; files it cannot read.
Expected<SOS2::HTTP::Request, String> nativeRequest(const ResourceRequest &request,
                                                    bool crossSiteRedirect) {
    if (!allowed(request.url())) return makeUnexpected("Unsupported network URL"_s);
    SOS2::HTTP::Request native;
    auto &url = request.url();
    native.tls = url.protocolIs("https"_s);
    native.host = text(url.host().toString());
    native.port = url.port().value_or(native.tls ? 443 : 80);
    native.method = text(request.httpMethod());
    native.target = text(url.path().toString());
    if (native.target.empty()) native.target = "/";
    if (url.hasQuery()) native.target += "?" + text(url.query().toString());
    for (auto &header : request.httpHeaderFields())
        if (!equalIgnoringASCIICase(header.key, "Cookie"_s))
            native.headers.emplace_back(text(header.key), text(header.value));
    auto cookies = SOS2::requestCookies(request, crossSiteRedirect);
    if (!cookies.empty()) native.headers.emplace_back("Cookie", std::move(cookies));
    if (RefPtr body = request.httpBody()) {
        // Blobs are measured where they are kept, before any is read.
        auto length = body->lengthInBytes();
        if (length > SOS2::HTTP::maximumBody)
            return makeUnexpected("Upload exceeds resource limit"_s);
        native.body.reserve(length);
        auto resolved = body->resolveBlobReferences();
        for (auto &element : resolved->elements()) {
            auto *bytes = std::get_if<Vector<uint8_t>>(&element.data);
            if (!bytes) return makeUnexpected("File uploads are unavailable"_s);
            native.body.insert(native.body.end(), bytes->begin(), bytes->end());
        }
    }
    return native;
}

// The response as WebCore sees it, its cookies stored. Without a type it is
// application/octet-stream, unless sniffed (sniffedType).
ResourceResponse makeResponse(const ResourceRequest &request, const SOS2::HTTP::Response &result,
                              bool crossSiteRedirect) {
    // Each Set-Cookie is independent: commas can be part of an Expires date.
    for (auto &header : result.headers)
        if (header.first == "set-cookie")
            SOS2::responseCookie(request, header.second, crossSiteRedirect);
    auto type = headerText(result.header("content-type"));
    String mime = extractMIMETypeFromMediaType(type);
    if (mime.isEmpty()) mime = "application/octet-stream"_s;
    ResourceResponse response(URL(request.url()), WTF::move(mime), -1,
                              extractCharsetFromMediaType(type).toString());
    response.setHTTPStatusCode(result.status);
    response.setHTTPStatusText(headerText(result.reason));
    response.setHTTPVersion(result.http2 ? "HTTP/2"_s : "HTTP/1.1"_s);
    response.setSource(ResourceResponse::Source::Network);
    for (auto &h : result.headers)
        response.addHTTPHeaderField(headerText(h.first), headerText(h.second));
    if (request.url().protocolIs("https"_s)) response.setCertificateInfo(CertificateInfo(true));
    return response;
}

// Where a redirect leads, or why it is not followed. Cookies and
// authorization stay behind on another origin.
Expected<ResourceRequest, String> redirectRequest(const ResourceRequest &request,
                                                  const ResourceResponse &response,
                                                  const std::string &location,
                                                  bool &crossSiteRedirect) {
    URL target(request.url(), locationText(location));
    if (!allowed(target) || (request.url().protocolIs("https"_s) && !target.protocolIs("https"_s)))
        return makeUnexpected("Unsafe redirect target"_s);
    crossSiteRedirect = crossSiteRedirect || SOS2::differentCookieSites(request.url(), target);
    ResourceRequest next = request;
    next.setURL(URL(target));
    next.redirectAsGETIfNeeded(request, response);
    if (!protocolHostAndPortAreEqual(request.url(), target)) {
        next.clearHTTPAuthorization();
        next.removeHTTPHeaderField(HTTPHeaderName::Cookie);
    }
    return next;
}

bool isRedirect(const SOS2::HTTP::Response &result) {
    return isHttpRedirectStatus(result.status) && !result.header("location").empty();
}

// A response that names no type, or an unknown one, takes the type its first
// bytes show (MIME Sniffing, its rules for an unknown type): pages and
// subresources, not XMLHttpRequest or fetch(), which do not sniff.
constexpr size_t sniffLength = 1445;

bool needsSniffing(const ResourceResponse &response) {
    auto mime = extractMIMETypeFromMediaType(response.httpHeaderField(HTTPHeaderName::ContentType));
    return mime.isEmpty() || equalLettersIgnoringASCIICase(mime, "unknown/unknown"_s) ||
           equalLettersIgnoringASCIICase(mime, "application/unknown"_s) || mime == "*/*"_s;
}

using namespace std::literals;

struct Signature {
    std::string_view bytes, mask; // a mask's zero bytes take any byte
    ASCIILiteral type;
};

// The standard's image and archive patterns, and the byte order marks of
// text.
const Signature signatures[] = {
    {"%!PS-Adobe-"sv, {}, "application/postscript"_s},
    {"\xfe\xff\0\0"sv, "\xff\xff\0\0"sv, "text/plain"_s},
    {"\xff\xfe\0\0"sv, "\xff\xff\0\0"sv, "text/plain"_s},
    {"\xef\xbb\xbf\0"sv, "\xff\xff\xff\0"sv, "text/plain"_s},
    {"\0\0\x01\0"sv, {}, "image/x-icon"_s},
    {"\0\0\x02\0"sv, {}, "image/x-icon"_s},
    {"BM"sv, {}, "image/bmp"_s},
    {"GIF87a"sv, {}, "image/gif"_s},
    {"GIF89a"sv, {}, "image/gif"_s},
    {"RIFF\0\0\0\0WEBPVP"sv, "\xff\xff\xff\xff\0\0\0\0\xff\xff\xff\xff\xff\xff"sv, "image/webp"_s},
    {"\x89PNG\r\n\x1a\n"sv, {}, "image/png"_s},
    {"\xff\xd8\xff"sv, {}, "image/jpeg"_s},
};

const Signature archives[] = {
    {"\x1f\x8b\x08"sv, {}, "application/x-gzip"_s},
    {"PK\x03\x04"sv, {}, "application/zip"_s},
    {"Rar!\x1a\x07\0"sv, {}, "application/x-rar-compressed"_s},
};

bool matches(std::span<const uint8_t> bytes, const Signature &signature) {
    if (bytes.size() < signature.bytes.size()) return false;
    for (size_t i = 0; i < signature.bytes.size(); ++i) {
        uint8_t mask = signature.mask.empty() ? 0xff : uint8_t(signature.mask[i]);
        if ((bytes[i] & mask) != uint8_t(signature.bytes[i])) return false;
    }
    return true;
}

// Markup a page may run as: the standard's tags, in any case, after
// whitespace and before a space or '>'.
const std::string_view markupTags[] = {
    "<!DOCTYPE HTML"sv,
    "<HTML"sv,
    "<HEAD"sv,
    "<SCRIPT"sv,
    "<IFRAME"sv,
    "<H1"sv,
    "<DIV"sv,
    "<FONT"sv,
    "<TABLE"sv,
    "<A"sv,
    "<STYLE"sv,
    "<TITLE"sv,
    "<B"sv,
    "<BODY"sv,
    "<BR"sv,
    "<P"sv,
    "<!--"sv,
};

String sniffedType(std::span<const uint8_t> bytes, bool scriptable) {
    bytes = bytes.first(std::min(bytes.size(), sniffLength));
    if (scriptable) {
        auto text = bytes;
        skipWhile<isASCIIWhitespace>(text);
        for (auto tag : markupTags)
            if (text.size() > tag.size() && (text[tag.size()] == ' ' || text[tag.size()] == '>') &&
                spanHasPrefixIgnoringASCIICase(text, std::span(tag)))
                return "text/html"_s;
        if (spanHasPrefix(text, "<?xml"_span)) return "text/xml"_s;
        if (spanHasPrefix(bytes, "%PDF-"_span)) return "application/pdf"_s;
    }
    for (auto &signature : signatures)
        if (matches(bytes, signature)) return signature.type;
    if (auto media = MIMESniffer::getMIMETypeFromContent(bytes); !media.isEmpty()) return media;
    for (auto &signature : archives)
        if (matches(bytes, signature)) return signature.type;
    bool binary = std::any_of(bytes.begin(), bytes.end(), [](uint8_t c) {
        return c <= 0x08 || c == 0x0b || (c >= 0x0e && c <= 0x1a) || (c >= 0x1c && c <= 0x1f);
    });
    return binary ? "application/octet-stream"_s : "text/plain"_s;
}

struct CacheEntry {
    std::string key, url;
    ResourceResponse response;
    Vector<uint8_t> body;
    MonotonicTime stored;
    WallTime wall;
    Seconds age, lifetime;
};

// A conservative private HTTP cache, bounded to eight 256 KiB decoded bodies.
// Explicit freshness only: no stale reuse, credentialled responses or Vary.
// WebCore retains responsibility for CSP/CORS and response-policy decisions.
std::vector<CacheEntry> cache;
constexpr size_t cacheBodyLimit = 256 * 1024;

void expireCache() {
    auto mono = MonotonicTime::now();
    auto wall = WallTime::now();
    std::erase_if(cache, [&](auto &entry) {
        auto resident = mono - entry.stored;
        return entry.age + resident >= entry.lifetime ||
               std::abs(((wall - entry.wall) - resident).value()) > 2;
    });
}

class NetworkLoad : public std::enable_shared_from_this<NetworkLoad> {
public:
    ResourceHandle *handle;
    ResourceRequest request;
    Timer timer;
    bool deferred = false, cancelled = false, waiting = false;
    bool crossSiteRedirect = false;
    MonotonicTime created = MonotonicTime::now();
    // loadTimeout starts with the first transport or cache hit. Waiting in the
    // six-load queue is not charged: loads behind slow ones must still start.
    std::optional<MonotonicTime> started;
    std::unique_ptr<SOS2::HTTP::Fetch> transport;
    bool receivedResponse = false;
    std::string cacheKey;
    std::optional<CacheEntry> cached, saving;
    // A response waiting for the bytes that tell its type, and those bytes.
    std::optional<ResourceResponse> sniffing;
    std::vector<uint8_t> held;

    NetworkLoad(ResourceHandle &handle, bool deferred)
        : handle(&handle), request(handle.firstRequest()), timer([this] { tick(); }),
          deferred(deferred) { }

    ~NetworkLoad() { releaseTransport(); }

    void releaseTransport() {
        if (transport) {
            transport.reset();
            --activeLoads;
        }
    }

    void stop() {
        cancelled = true;
        timer.stop();
        releaseTransport();
        cached.reset();
        saving.reset();
        sniffing.reset();
        held.clear();
    }

    void fail(const String &message, int code = 1) {
        stop();
        if (handle->client())
            handle->client()->didFail(handle, {"SOS2Network"_s, code, request.url(), message});
    }

    bool begin() {
        auto native = nativeRequest(request, crossSiteRedirect);
        if (!native) {
            fail(native.error());
            return false;
        }
        expireCache();
        cacheKey.clear();
        bool cacheable = native->method == "GET" && !request.httpBody();
        for (auto &header : native->headers) {
            auto name = SOS2::HTTP::lower(header.first);
            if (name == "cookie" || name == "authorization" || name == "range" ||
                name == "cache-control" || name == "pragma" || name.starts_with("if-"))
                cacheable = false;
        }
        auto policy = request.cachePolicy();
        if (policy != ResourceRequestCachePolicy::UseProtocolCachePolicy &&
            policy != ResourceRequestCachePolicy::ReturnCacheDataElseLoad &&
            policy != ResourceRequestCachePolicy::ReturnCacheDataDontLoad)
            cacheable = false;
        if (native->method != "GET" && native->method != "HEAD") cache.clear();
        else if (!cacheable) {
            auto url = text(request.url().string());
            std::erase_if(cache, [&](auto &entry) { return entry.url == url; });
        }
        if (cacheable) {
            cacheKey = text(request.url().string()) + '\n' +
                       text(request.firstPartyForCookies().string()) + '\n';
            auto headers = native->headers;
            for (auto &header : headers) header.first = SOS2::HTTP::lower(header.first);
            std::sort(headers.begin(), headers.end());
            for (auto &header : headers) cacheKey += header.first + ": " + header.second + '\n';
            for (auto at = cache.begin(); at != cache.end(); ++at)
                if (at->key == cacheKey) {
                    cached = *at;
                    auto recent = std::move(*at);
                    cache.erase(at);
                    cache.push_back(std::move(recent));
                    cached->response.setSource(ResourceResponse::Source::MemoryCache);
                    auto age = cached->age + (MonotonicTime::now() - cached->stored);
                    cached->response.setHTTPHeaderField(
                        HTTPHeaderName::Age, String::number(static_cast<unsigned>(age.value())));
                    receivedResponse = false;
                    return true;
                }
        }
        if (policy == ResourceRequestCachePolicy::ReturnCacheDataDontLoad) {
            fail("No fresh cached response available"_s);
            return false;
        }
        receivedResponse = false;
        transport = std::make_unique<SOS2::HTTP::Fetch>(WTF::move(*native));
        ++activeLoads;
        return true;
    }

    // The body follows from the next tick once WebCore takes the response,
    // which a subresource does before didReceiveResponse returns. Not sooner:
    // the bytes that came with the headers would often go alone, and the rest
    // a tick later, after the loads the page started meanwhile. An iframe's
    // load event could then come before the script that follows the iframe.
    void respond(ResourceResponse &&response) {
        waiting = true;
        receivedResponse = true;
        handle->didReceiveResponse(WTF::move(response), [self = shared_from_this()]() {
            if (self->cancelled || !self->handle->client()) return;
            self->waiting = false;
        });
    }

    void tick() {
        auto self = shared_from_this();
        Ref protectedHandle{*handle};
        if (cancelled) return;
        if (!handle->client()) {
            stop();
            return;
        }
        if (started && MonotonicTime::now() - *started > loadTimeout) {
            fail("Resource load timed out"_s, -4);
            return;
        }
        if (deferred || waiting) return;
        if (!transport && !cached) {
            if (activeLoads >= 6) return;
            if (!begin()) return;
            if (!started) started = MonotonicTime::now();
        }
        if (cached) {
            if (!receivedResponse) {
                handle->checkTAO(cached->response);
                respond(ResourceResponse(cached->response));
                return;
            }
            auto data = SharedBuffer::create(WTF::move(cached->body));
            cached.reset();
            if (data->size()) handle->client()->didReceiveBuffer(handle, data.get(), data->size());
            if (cancelled || !handle->client()) return;
            cancelled = true;
            timer.stop();
            NetworkLoadMetrics metrics;
            metrics.complete = true;
            handle->client()->didFinishLoading(handle, metrics);
            return;
        }
        transport->poll();
        // A single poll may return both valid response headers and a body
        // decoding error. Deliver the response before failing its body.
        if (!transport->error().empty() && (receivedResponse || !transport->headersReady())) {
            auto message = String::fromUTF8(transport->error());
            int code = transport->errorCode();
            fail(message, code);
            return;
        }
        if (sniffing) {
            auto chunk = transport->takeData();
            held.insert(held.end(), chunk.begin(), chunk.end());
            if (held.size() < sniffLength && !transport->done() && transport->error().empty())
                return;
            sniffing->setMimeType(sniffedType(held, !sniffing->isNosniff()));
            if (saving) saving->response.setMimeType(String(sniffing->mimeType()));
            respond(*std::exchange(sniffing, std::nullopt));
            return;
        }
        if (receivedResponse) {
            auto chunk = transport->takeData();
            // The bytes that were sniffed go first.
            if (!held.empty()) {
                held.insert(held.end(), chunk.begin(), chunk.end());
                chunk = std::exchange(held, {});
            }
            if (!chunk.empty()) {
                if (saving) {
                    if (chunk.size() > cacheBodyLimit - saving->body.size()) saving.reset();
                    else saving->body.append(std::span<const uint8_t>(chunk.data(), chunk.size()));
                }
                Vector<uint8_t> bytes;
                bytes.append(std::span<const uint8_t>(chunk.data(), chunk.size()));
                auto data = SharedBuffer::create(WTF::move(bytes));
                handle->client()->didReceiveBuffer(handle, data.get(), data->size());
                if (cancelled || !handle->client()) return;
            }
            if (transport->done()) {
                if (saving) {
                    // Include download time in response age. Only completed,
                    // successfully decoded bodies can enter the cache.
                    auto now = MonotonicTime::now();
                    saving->age += now - saving->stored;
                    saving->stored = now;
                    saving->wall = WallTime::now();
                    if (saving->age < saving->lifetime) {
                        std::erase_if(cache, [&](auto &entry) { return entry.key == saving->key; });
                        if (cache.size() == 8) cache.erase(cache.begin());
                        cache.push_back(WTF::move(*saving));
                    }
                    saving.reset();
                }
                releaseTransport();
                cancelled = true;
                timer.stop();
                NetworkLoadMetrics metrics;
                metrics.complete = true;
                handle->client()->didFinishLoading(handle, metrics);
            }
            return;
        }
        if (!transport->headersReady()) return;
        auto &result = transport->response();
        auto response = makeResponse(request, result, crossSiteRedirect);
        if (!cacheKey.empty() && result.status == 200 && response.date() &&
            response.cacheControlMaxAge() &&
            (response.httpHeaderField(HTTPHeaderName::Age).isEmpty() || response.age()) &&
            !response.cacheControlContainsNoCache() && !response.cacheControlContainsNoStore() &&
            response.httpHeaderField(HTTPHeaderName::Vary).isEmpty() &&
            response.httpHeaderField(HTTPHeaderName::SetCookie).isEmpty()) {
            auto now = MonotonicTime::now();
            auto wall = WallTime::now();
            auto age =
                std::max(wall - *response.date(), response.age().value_or(0_s) + (now - created));
            auto lifetime = std::min(*response.cacheControlMaxAge(), 60_s);
            if (age < lifetime)
                saving = CacheEntry{
                    cacheKey, text(request.url().string()), response, {}, now, wall, age, lifetime};
        }
        handle->checkTAO(response);
        if (isRedirect(result)) {
            auto next =
                redirectRequest(request, response, result.header("location"), crossSiteRedirect);
            if (!next) {
                fail(next.error());
                return;
            }
            if (!protocolHostAndPortAreEqual(request.url(), next->url()))
                handle->markAsHavingCrossOriginRedirect();
            handle->incrementRedirectCount();
            waiting = true;
            releaseTransport();
            // WebCore applies fetch redirect mode, CORS, CSP and referrer policy
            // before it approves a new request. Never follow a redirect internally.
            handle->client()->willSendRequestAsync(handle, WTF::move(*next), WTF::move(response),
                                                   [self](ResourceRequest &&approved) {
                                                       if (self->cancelled) return;
                                                       if (approved.isNull()) {
                                                           self->stop();
                                                           return;
                                                       }
                                                       self->request = WTF::move(approved);
                                                       self->waiting = false;
                                                   });
            return;
        }
        if (handle->shouldContentSniff() && needsSniffing(response)) sniffing = WTF::move(response);
        else respond(WTF::move(response));
    }
};
}

ResourceHandle::~ResourceHandle() { cancel(); }

ResourceHandleInternal::~ResourceHandleInternal() = default;

bool ResourceHandle::start() {
    if (loads.size() >= 128) {
        scheduleFailure(BlockedFailure);
        return true;
    }
    auto load = std::make_shared<NetworkLoad>(*this, d->m_defersLoading);
    loads.emplace(this, load);
    // Begun on the event loop's next turn, then looked at every 10 ms.
    load->timer.start(0_s, 10_ms);
    return true;
}

void ResourceHandle::cancel() {
    d->m_failureTimer.stop();
    auto at = loads.find(this);
    if (at != loads.end()) {
        at->second->stop();
        loads.erase(at);
    }
    d->m_client = nullptr;
}

void ResourceHandle::platformSetDefersLoading(bool value) {
    auto at = loads.find(this);
    if (at != loads.end()) at->second->deferred = value;
}

// A load the page waits for (a synchronous XMLHttpRequest and its
// preflight): the main thread does nothing else until it ends, looking every
// millisecond at what the network thread has, for as long as any load may
// take: the standard gives it no timeout (xhr/sync-no-timeout), so the 10 s
// FrameLoader asks for is not kept. Redirects are followed here; WebCore then
// checks where they led as it checks the response (DocumentThreadableLoader).
// It does not sniff, and leaves the cache alone but for what a method other
// than GET or HEAD clears. data: URLs and the browser's own pages never come
// here (web_platform.cpp).
void ResourceHandle::platformLoadResourceSynchronously(
    NetworkingContext *, const ResourceRequest &firstRequest, StoredCredentialsPolicy,
    SecurityOrigin *, ResourceError &error, ResourceResponse &response, Vector<uint8_t> &data) {
    ResourceRequest request = firstRequest;
    auto failWith = [&](const String &message, int code = 1) {
        error = {"SOS2Network"_s, code, request.url(), message};
        response = {};
        data.clear();
    };
    auto deadline = MonotonicTime::now() + loadTimeout;
    bool crossSiteRedirect = false;
    data.clear();
    for (unsigned redirects = 0;; ++redirects) {
        auto native = nativeRequest(request, crossSiteRedirect);
        if (!native) return failWith(native.error());
        if (native->method != "GET" && native->method != "HEAD") cache.clear();
        SOS2::HTTP::Fetch transport(WTF::move(*native));
        // Waits until ready says so, else fails the load: on the transport's
        // error, or when the time is up.
        auto wait = [&](auto ready) {
            for (;;) {
                transport.poll();
                if (ready()) return true;
                if (!transport.error().empty()) {
                    failWith(String::fromUTF8(transport.error()), transport.errorCode());
                    return false;
                }
                if (MonotonicTime::now() > deadline) {
                    failWith("Resource load timed out"_s, -4);
                    return false;
                }
                struct timespec pause = {0, 1000000};
                nanosleep(&pause, nullptr);
            }
        };
        // Headers that came with an error in their body's first bytes still
        // count: a redirect is followed, as an asynchronous load does.
        if (!wait([&] { return transport.headersReady(); })) return;
        auto &result = transport.response();
        response = makeResponse(request, result, crossSiteRedirect);
        if (!isRedirect(result)) {
            // Every byte, without an error: done() is true for a failed load too.
            wait([&] {
                auto chunk = transport.takeData();
                data.append(std::span<const uint8_t>(chunk.data(), chunk.size()));
                return transport.done() && transport.error().empty();
            });
            return;
        }
        if (redirects == maximumRedirects) return failWith("Too many redirects"_s);
        auto next =
            redirectRequest(request, response, result.header("location"), crossSiteRedirect);
        if (!next) return failWith(next.error());
        request = WTF::move(*next);
    }
}

void ResourceHandle::receivedCredential(const AuthenticationChallenge &, const Credential &) {
    scheduleFailure(BlockedFailure);
}

void ResourceHandle::receivedRequestToContinueWithoutCredential(const AuthenticationChallenge &) {
    scheduleFailure(BlockedFailure);
}

void ResourceHandle::receivedCancellation(const AuthenticationChallenge &) { cancel(); }

void ResourceHandle::receivedRequestToPerformDefaultHandling(const AuthenticationChallenge &) {
    scheduleFailure(BlockedFailure);
}

void ResourceHandle::receivedChallengeRejection(const AuthenticationChallenge &) {
    scheduleFailure(BlockedFailure);
}
}

namespace SOS2 {
using namespace WebCore;

namespace {
// SOS2 has no WebSocket transport. WebCore stops the page when its socket
// provider gives no channel (WebSocket::connect's RELEASE_ASSERT), as
// pageConfigurationWithEmptyClients's does, so every page that opened one
// (Twitch, TikTok and ESPN among them) died. Here each connection fails as one
// to a server that can't be reached: the error event, then close with code
// 1006, after the provider's delay, as a real channel reports them. Workers'
// sockets reach this channel on the main thread too
// (WorkerThreadableWebSocketChannel).
class UnreachableWebSocketChannel final : public RefCounted<UnreachableWebSocketChannel>,
                                          public ThreadableWebSocketChannel {
    WTF_DEPRECATED_MAKE_FAST_ALLOCATED(UnreachableWebSocketChannel);

public:
    static Ref<UnreachableWebSocketChannel> create(WebSocketChannelClient &client, Seconds delay) {
        return adoptRef(*new UnreachableWebSocketChannel(client, delay));
    }

    void ref() const final { RefCounted::ref(); }

    void deref() const final { RefCounted::deref(); }

    ConnectStatus connect(const URL &, const String &) final {
        RunLoop::mainSingleton().dispatchAfter(delay, [channel = Ref{*this}] {
            // Each unless the socket has disconnected by then.
            if (RefPtr client = channel->client.get())
                client->didReceiveMessageError("WebSocket is unavailable"_s);
            if (RefPtr client = channel->client.get())
                client->didClose(0, WebSocketChannelClient::ClosingHandshakeIncomplete,
                                 CloseEventCodeAbnormalClosure, {});
        });
        return ConnectStatus::OK;
    }

    String subprotocol() final { return {}; }

    String extensions() final { return {}; }

    void send(CString &&) final { }

    void send(const JSC::ArrayBuffer &, unsigned, unsigned) final { }

    void send(Blob &) final { }

    // The pending report closes the socket either way.
    void close(int, const String &) final { }

    void fail(String &&) final { }

    void disconnect() final { client = nullptr; }

    void suspend() final { }

    void resume() final { }

    WebSocketChannelIdentifier progressIdentifier() const final { return identifier; }

    bool hasCreatedHandshake() const final { return false; }

    bool isConnected() const final { return false; }

    ResourceRequest clientHandshakeRequest(const CookieGetter &) const final { return {}; }

    const ResourceResponse &serverHandshakeResponse() const final { return response; }

private:
    UnreachableWebSocketChannel(WebSocketChannelClient &client, Seconds delay)
        : client(client), delay(delay) { }

    ThreadSafeWeakPtr<WebSocketChannelClient> client;
    Seconds delay;
    WebSocketChannelIdentifier identifier = WebSocketChannelIdentifier::generate();
    ResourceResponse response;
};

class NativeSocketProvider final : public SocketProvider {
public:
    RefPtr<ThreadableWebSocketChannel> createWebSocketChannel(Document &,
                                                              WebSocketChannelClient &client,
                                                              IsInitiatedByDedicatedWorker) final {
        return UnreachableWebSocketChannel::create(client, nextDelay());
    }

    std::pair<RefPtr<WebTransportSession>, Ref<WebTransportSessionPromise>>
    initializeWebTransportSession(ScriptExecutionContext &, WebTransportSessionClient &,
                                  const URL &, const WebTransportOptions &) final {
        return {nullptr, WebTransportSessionPromise::createAndReject()};
    }

private:
    // A real server's failure takes a round trip, and a page that opens its
    // socket again from onclose would otherwise retry at every turn of its
    // loop: a failure within a minute of the last waits twice as long as the
    // one before, from 0.25 s up to 30 s; the first fails at once.
    Seconds nextDelay() {
        auto now = MonotonicTime::now();
        delay = now - last > 60_s ? 0_s : std::min(std::max(delay * 2, 250_ms), 30_s);
        last = now;
        return delay;
    }

    MonotonicTime last;
    Seconds delay;
};
}

void configureNetwork(PageConfiguration &configuration) {
    configuration.socketProvider = adoptRef(*new NativeSocketProvider);
}
}

namespace WTF::Persistence {
// A past verification result is never a persistent TLS identity. SOS2 has no
// certificate inspection/archive format yet; disk data cannot restore trust.
void Coder<WebCore::CertificateInfo>::encodeForPersistence(Encoder &encoder,
                                                           const WebCore::CertificateInfo &) {
    encoder << uint8_t(0);
}

std::optional<WebCore::CertificateInfo>
Coder<WebCore::CertificateInfo>::decodeForPersistence(Decoder &decoder) {
    std::optional<uint8_t> version;
    decoder >> version;
    if (!version || *version) return std::nullopt;
    return WebCore::CertificateInfo();
}
}
