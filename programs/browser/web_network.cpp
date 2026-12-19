#include "config.h"
#include "web_network.h"
#include "web_content.h"
#include "web_serviceworkers.h"
#include "web_storage.h"
#include "web_websocket.h"
#include <WebCore/BackForwardCache.h>
#include <WebCore/BlobData.h>
#include <WebCore/CacheValidation.h>
#include <WebCore/ClientOrigin.h>
#include <WebCore/ContentSecurityPolicy.h>
#include <WebCore/CrossOriginAccessControl.h>
#include <WebCore/CrossOriginEmbedderPolicy.h>
#include <WebCore/Document.h>
#include <WebCore/FetchOptions.h>
#include <WebCore/FormData.h>
#include <WebCore/FrameLoader.h>
#include <WebCore/DNS.h>
#include <WebCore/DocumentLoader.h>
#include <WebCore/HTTPHeaderNames.h>
#include <WebCore/HTTPParsers.h>
#include <WebCore/HTTPStatusCodes.h>
#include <WebCore/LocalFrame.h>
#include <WebCore/LocalFrameInlines.h>
#include <WebCore/MIMESniffer.h>
#include <WebCore/MemoryCache.h>
#include <WebCore/NetworkLoadMetrics.h>
#include <WebCore/NetworkingContext.h>
#include <WebCore/OriginAccessPatterns.h>
#include <WebCore/PageConfiguration.h>
#include <WebCore/ResourceHandle.h>
#include <WebCore/SecurityOrigin.h>
#include "platform/network/ResourceHandleInternal.h"
#include "platform/WebCorePersistentCoders.h"
#include <WebCore/ResourceHandleClient.h>
#include <WebCore/ResourceLoader.h>
#include <WebCore/ResourceError.h>
#include <WebCore/ResourceResponse.h>
#include <WebCore/SharedBuffer.h>
#include <WebCore/SocketProvider.h>
#include <WebCore/SubresourceLoader.h>
#include <WebCore/ThreadableWebSocketChannel.h>
#include <WebCore/Timer.h>
#include <WebCore/WebSocketChannelClient.h>
#include <WebCore/WebTransportSession.h>
#include <pal/text/TextEncoding.h>
#include <wtf/ASCIICType.h>
#include <wtf/CompletionHandler.h>
#include <wtf/FileHandle.h>
#include <wtf/FileSystem.h>
#include <wtf/RunLoop.h>
#include <wtf/text/Base64.h>
#include <wtf/text/CString.h>
#include <wtf/text/ParsingUtilities.h>
#include <wtf/persistence/PersistentEncoder.h>
#include <wtf/persistence/PersistentDecoder.h>
#include <list>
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
    return url.isValid() && url.protocolIsInHTTPFamily() &&
           !host.endsWithIgnoringASCIICase(".sos2.local"_s) && url.string().length() <= 8192 &&
           portAllowed(url) && !isIPAddressDisallowed(url);
}

// Header values are bytes (Fetch's byte sequences, JavaScript's ByteString):
// each character of a value is one byte, and each byte one character.
std::string headerBytes(const String &value) {
    auto latin1 = value.latin1();
    return {latin1.data(), latin1.length()};
}

String headerText(const std::string &value) {
    return String(std::span(reinterpret_cast<const Latin1Character *>(value.data()), value.size()));
}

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

// The most a load takes.
constexpr Seconds loadTimeout = 120_s;

// A file of a body, as much of it as its part covers: a file control's file,
// or a slice of one (Blob.slice). Whether it could be read whole.
bool appendFile(std::vector<uint8_t> &body, const FormDataElement::EncodedFileData &part) {
    auto file = FileSystem::openFile(part.filename, FileSystem::FileOpenMode::Read);
    auto size = file ? file.size() : std::nullopt;
    if (!size || part.fileStart < 0 || uint64_t(part.fileStart) > *size ||
        !file.seek(part.fileStart, FileSystem::FileSeekOrigin::Beginning))
        return false;
    uint64_t length = *size - part.fileStart;
    if (part.fileLength != BlobDataItem::toEndOfFile)
        length = std::min<uint64_t>(length, part.fileLength);
    auto at = body.size();
    if (length > SOS2::HTTP::maximumBody - at) return false;
    body.resize(at + length);
    for (auto rest = std::span(body).subspan(at); !rest.empty();) {
        auto read = file.read(rest);
        if (!read || !*read) return false;
        rest = rest.subspan(*read);
    }
    return true;
}

// The request as the transport sends it, or why it cannot be sent. Blob parts
// of a body are read from the page's blobs, files from the file system.
Expected<SOS2::HTTP::Request, String> nativeRequest(const ResourceRequest &request,
                                                    bool crossSiteRedirect) {
    if (!allowed(request.url())) return makeUnexpected("Unsupported network URL"_s);
    SOS2::HTTP::Request native;
    auto &url = request.url();
    native.tls = url.protocolIs("https"_s);
    native.host = SOS2::utf8(url.host().toString());
    native.port = url.port().value_or(native.tls ? 443 : 80);
    native.method = SOS2::utf8(request.httpMethod());
    native.target = SOS2::utf8(url.path().toString());
    if (native.target.empty()) native.target = "/";
    if (url.hasQuery()) native.target += "?" + SOS2::utf8(url.query().toString());
    // EventSource's Last-Event-ID is text, which its standard sends as UTF-8.
    for (auto &header : request.httpHeaderFields())
        if (!equalIgnoringASCIICase(header.key, "Cookie"_s))
            native.headers.emplace_back(SOS2::utf8(header.key),
                                        header.keyAsHTTPHeaderName == HTTPHeaderName::LastEventID
                                            ? SOS2::utf8(header.value)
                                            : headerBytes(header.value));
    // The languages a browser's network layer adds, as WebKit's does with its
    // application's: SOS2's English, as Safari asks for it.
    if (!request.httpHeaderFields().contains(HTTPHeaderName::AcceptLanguage))
        native.headers.emplace_back("Accept-Language", "en-US,en;q=0.9");
    // A user name and password in the address, where XMLHttpRequest's open()
    // puts its own, go as Basic authentication from the first request
    // (Fetch's authentication entry from the URL), when the request carries
    // credentials.
    if (url.hasCredentials() && request.allowCookies() &&
        !request.httpHeaderFields().contains(HTTPHeaderName::Authorization)) {
        auto pair = makeString(PAL::decodeURLEscapeSequences(url.user()), ':',
                               PAL::decodeURLEscapeSequences(url.password()))
                        .utf8();
        native.headers.emplace_back("Authorization",
                                    "Basic " + SOS2::utf8(base64EncodeToString(asBytes(pair.span()))));
    }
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
            if (auto *bytes = std::get_if<Vector<uint8_t>>(&element.data))
                native.body.insert(native.body.end(), bytes->begin(), bytes->end());
            else if (auto *file = std::get_if<FormDataElement::EncodedFileData>(&element.data);
                     !file || !appendFile(native.body, *file))
                return makeUnexpected("Cannot read an uploaded file"_s);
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
    // An empty Location names no address, as WebCore reads it
    // (ResourceRequest::redirectedRequest): following it fails.
    if (location.empty()) return makeUnexpected("Redirect without an address"_s);
    URL target(request.url(), locationText(location));
    if (!allowed(target)) return makeUnexpected("Unsafe redirect target"_s);
    crossSiteRedirect = crossSiteRedirect || SOS2::differentCookieSites(request.url(), target);
    ResourceRequest next = request;
    next.setURL(URL(target));
    next.redirectAsGETIfNeeded(request, response);
    if (!protocolHostAndPortAreEqual(request.url(), target)) {
        next.clearHTTPAuthorization();
        next.removeHTTPHeaderField(HTTPHeaderName::Cookie);
    }
    if (!next.httpReferrer().isEmpty()) {
        URL referrerURL(next.httpReferrer());
        if (referrerURL.protocolIs("https"_s) && !target.protocolIs("https"_s))
            next.clearHTTPReferrer();
        else if (!protocolHostAndPortAreEqual(request.url(), target)) {
            if (!referrerURL.isValid()) next.clearHTTPReferrer();
            else {
                auto referrerOrigin = SecurityOrigin::create(referrerURL);
                if (referrerOrigin->isOpaque()) next.clearHTTPReferrer();
                else next.setHTTPReferrer(makeString(referrerOrigin->toString(), '/'));
            }
        }
    }
    return next;
}

// A redirect status with a Location header, an empty one included.
bool isRedirect(const SOS2::HTTP::Response &result) {
    return isHttpRedirectStatus(result.status) &&
           std::ranges::any_of(result.headers,
                               [](auto &header) { return header.first == "location"; });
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

// Keepalive fetches (fetch's keepalive flag), whose requests outlive their
// page or worker: WebKit's network process keeps such a load that is
// cancelled before its response comes (NetworkResourceLoader::abort), its
// page or worker gone or a script's abort, and so do these.
// The redirects that the request of such a load follows once cancelled,
// without WebCore: in fetch's "follow" mode, those WebCore's loader would
// follow (SubresourceLoader's checkRedirectionCrossOriginAccessControl), as
// WebKit's network process checks them for such loads. In no-cors mode any;
// in same-origin mode those within its origin; in CORS mode a cross-origin
// request's redirect passes the CORS check, and its origin turns opaque on
// the way to yet another origin.
struct OrphanRedirects {
    bool follow = false;
    FetchOptions::Mode mode = FetchOptions::Mode::NoCors;
    RefPtr<SecurityOrigin> origin; // the request's, null if unknown
    StoredCredentialsPolicy credentials = StoredCredentialsPolicy::DoNotUse;
    bool secure = false; // a secure context's request
    OptionSet<HTTPHeadersToKeepFromCleaning> headersToKeep = {};
    std::shared_ptr<ContentSecurityPolicy> csp;
    URL initialURL;
};

// How a keepalive load's request follows redirects once cancelled. Without
// an origin to check them for, only a no-cors request follows them.
OrphanRedirects orphanRedirects(const ResourceLoaderOptions &options,
                                RefPtr<SecurityOrigin> &&origin, const URL &requestURL,
                                std::shared_ptr<ContentSecurityPolicy> csp = nullptr) {
    OrphanRedirects redirects{};
    redirects.follow = options.redirect == FetchOptions::Redirect::Follow;
    redirects.mode = options.mode;
    redirects.origin = WTF::move(origin);
    if (options.mode != FetchOptions::Mode::NoCors && !redirects.origin) redirects.follow = false;
    redirects.secure = (redirects.origin && redirects.origin->isPotentiallyTrustworthy()) ||
                       requestURL.protocolIs("https"_s);
    if (options.credentials == FetchOptions::Credentials::Include)
        redirects.credentials = StoredCredentialsPolicy::Use;
    redirects.headersToKeep = options.httpHeadersToKeep;
    redirects.csp = WTF::move(csp);
    redirects.initialURL = requestURL;
    return redirects;
}

static bool isSimpleOrphanRequest(const ResourceRequest &request,
                                  OptionSet<HTTPHeadersToKeepFromCleaning> headersToKeep) {
    ResourceRequest cleaned = request;
    cleanHTTPRequestHeadersForAccessControl(cleaned, headersToKeep);
    return isSimpleCrossOriginAccessRequest(cleaned.httpMethod(), cleaned.httpHeaderFields());
}

// Whether the next request may follow the response (OrphanRedirects), with
// an opaque origin from now on where it turns so. A secure context's goes to
// no address that is not (mixed content). Unless its credentials mode is
// include, cookies go no further once it leaves its origin, as fetch's
// response tainting decides. WebCore's loader does both for a live load.
bool mayFollow(OrphanRedirects &redirects, const ResourceRequest &request,
               const ResourceResponse &response, ResourceRequest &next) {
    if (redirects.secure && !SecurityOrigin::create(next.url())->isPotentiallyTrustworthy())
        return false;
    if (redirects.csp &&
        !redirects.csp->allowConnectToSource(
            next.url(), std::nullopt, ContentSecurityPolicy::RedirectResponseReceived::Yes,
            redirects.initialURL))
        return false;
    RefPtr origin = redirects.origin;
    auto sameOrigin = [&](const URL &url) {
        return origin && origin->isSameOriginAs(SecurityOrigin::create(url));
    };
    if (redirects.credentials != StoredCredentialsPolicy::Use && !sameOrigin(next.url()))
        next.setAllowCookies(false);
    if (redirects.mode == FetchOptions::Mode::NoCors) return true;
    bool crossOrigin = !sameOrigin(request.url());
    if (redirects.mode != FetchOptions::Mode::Cors) return !crossOrigin && sameOrigin(next.url());
    if ((crossOrigin || !sameOrigin(next.url())) &&
        !validateCrossOriginRedirectionURL(next.url()).isNull())
        return false;
    if (!crossOrigin) {
        if (!sameOrigin(next.url())) {
            // Keepalive orphans have no preflight runner; reject non-simple transitions.
            if (!isSimpleOrphanRequest(next, redirects.headersToKeep)) return false;
            next.setHTTPOrigin(origin->toString());
        }
        return true;
    }
    if (!passesAccessControlCheck(response, redirects.credentials, *origin, nullptr))
        return false;
    if (!protocolHostAndPortAreEqual(request.url(), next.url())) {
        // Cross-origin redirect to another origin requires a preflight if non-simple.
        if (!isSimpleOrphanRequest(next, redirects.headersToKeep)) return false;
        redirects.origin = SecurityOrigin::createOpaque();
        next.setHTTPOrigin(redirects.origin->toString());
    }
    return true;
}

struct KeepaliveLoad {
    WeakPtr<ResourceLoader> loader;
    OrphanRedirects redirects;
};

Vector<KeepaliveLoad> keepaliveLoaders;

// The keepalive load a handle carries.
const KeepaliveLoad *keptAlive(ResourceHandle &handle) {
    for (auto &load : keepaliveLoaders) {
        RefPtr loader = load.loader.get();
        if (loader && loader->handle() == &handle) return &load;
    }
    return nullptr;
}

OptionSet<ClearSiteDataValue> clearSiteData(const ResourceRequest &, const ResourceResponse &);

// The transports of the cancelled keepalive loads: they send their requests,
// store what their responses set, as any load's, and follow the redirects
// they may (OrphanRedirects); the bodies are dropped. They do not count
// among the six active loads: the page that comes next loads beside them.
class Orphans {
public:
    // started: when the transport started, which loadTimeout counts from;
    // followed: the redirects that led to its request.
    void add(std::unique_ptr<SOS2::HTTP::Fetch> &&transport, MonotonicTime started,
             const ResourceRequest &request, bool crossSiteRedirect,
             const OrphanRedirects &redirects, unsigned followed) {
        if (transports.size() >= 32) return;
        transports.push_back({WTF::move(transport), started, request, crossSiteRedirect,
                              redirects, followed});
        if (!timer.isActive()) timer.startRepeating(50_ms);
    }

private:
    struct Orphan {
        std::unique_ptr<SOS2::HTTP::Fetch> transport;
        MonotonicTime started;
        ResourceRequest request;
        bool crossSiteRedirect;
        OrphanRedirects redirects;
        unsigned followed;
        bool answered = false; // its response's headers were taken
    };

    // A response, once its headers are in: its cookies stored and its
    // Clear-Site-Data applied, and a redirect followed if it may be, its
    // transport then the next request's: true.
    static bool answer(Orphan &orphan) {
        orphan.answered = true;
        auto &result = orphan.transport->response();
        auto response = makeResponse(orphan.request, result, orphan.crossSiteRedirect);
        clearSiteData(orphan.request, response);
        if (!isRedirect(result)) return false;
        if (!orphan.redirects.follow || orphan.followed >= SOS2::maximumRedirects) return false;
        auto next = redirectRequest(orphan.request, response, result.header("location"),
                                    orphan.crossSiteRedirect);
        if (!next || !mayFollow(orphan.redirects, orphan.request, response, *next)) return false;
        auto native = nativeRequest(*next, orphan.crossSiteRedirect);
        if (!native) return false;
        orphan.transport = std::make_unique<SOS2::HTTP::Fetch>(WTF::move(*native));
        orphan.request = WTF::move(*next);
        orphan.answered = false;
        ++orphan.followed;
        return true;
    }

    void poll() {
        std::erase_if(transports, [](auto &orphan) {
            orphan.transport->poll();
            if (!orphan.answered && orphan.transport->headersReady() && answer(orphan))
                return false;
            auto &transport = *orphan.transport;
            transport.takeData();
            return transport.done() || !transport.error().empty() ||
                   MonotonicTime::now() - orphan.started > loadTimeout;
        });
        if (transports.empty()) timer.stop();
    }

    std::vector<Orphan> transports;
    Timer timer{[this] { poll(); }};
};

Orphans &orphans() {
    static NeverDestroyed<Orphans> orphans;
    return orphans;
}

// Sends the request of a keepalive load cancelled before it sent it: one
// not yet begun, or the next request of the redirects it followed.
void sendOrphaned(const ResourceRequest &request, bool crossSiteRedirect,
                  const OrphanRedirects &redirects, unsigned followed = 0) {
    auto native = nativeRequest(request, crossSiteRedirect);
    if (!native) return;
    orphans().add(std::make_unique<SOS2::HTTP::Fetch>(WTF::move(*native)), MonotonicTime::now(),
                  request, crossSiteRedirect, redirects, followed);
}

// The page process's HTTP cache (RFC 9111), kept in memory: up to 4 MiB of
// response bodies, the least recently used dropped first. It decides as
// WebKit's network process does (NetworkCache): what it keeps, when an entry
// answers as it is, when it is revalidated with its validators first, and
// which cache modes (fetch's, as ResourceRequestCachePolicy) pass it by. A
// redirect is kept as its response and followed again from it. WebCore
// still applies CSP, CORS and the like to what the cache answers.
struct CacheEntry {
    std::string key;
    SecurityOriginData topOrigin;
    ResourceResponse response;
    RefPtr<SharedBuffer> body;
    // The request's values of the headers the response varies on (Vary).
    std::vector<std::pair<std::string, std::string>> varying;
    // When the response came, or was last revalidated, by both clocks. Ages
    // go by the wall clock, which jumps when SOS2 sets it from the network:
    // an entry is dropped then.
    WallTime wall = WallTime::now();
    MonotonicTime monotonic = MonotonicTime::now();
};

std::list<CacheEntry> cache; // the least recently used first; a hit moves no other
size_t cacheBytes = 0;
constexpr size_t cacheEntryLimit = 1024 * 1024, cacheLimit = 4 * 1024 * 1024, cacheEntries = 256;

size_t bodySize(const CacheEntry &entry) { return entry.body ? entry.body->size() : 0; }

template <typename Match> void forgetCached(const Match &match) {
    std::erase_if(cache, [&](auto &entry) {
        if (!match(entry)) return false;
        cacheBytes -= bodySize(entry);
        return true;
    });
}

SecurityOriginData partitionOriginFor(const ResourceRequest &request) {
    auto &firstParty = request.firstPartyForCookies();
    return firstParty.isEmpty() ? SecurityOriginData::fromURL(request.url())
                                : SecurityOriginData::fromURL(firstParty);
}

// What a response is kept under: its address without fragment, the top-level
// site partition and whether the request sent credentials, as browsers key
// their caches. Not the Origin header: a soft update's script request has
// one that the page's own fetch of the same script did not
// (updateViaCache "all"), and a CORS check reads the response kept either way.
std::string keyFor(const ResourceRequest &request) {
    URL url = request.url();
    url.removeFragmentIdentifier();
    auto top = partitionOriginFor(request);
    return SOS2::utf8(url.string()) + '\n' + SOS2::utf8(top.toString()) + '\n' +
           (request.allowCookies() ? '1' : '0');
}

// A method that may change what is at an address makes what is kept of it
// stale, in every partition (RFC 9111 4.4).
void forgetAddress(const URL &address) {
    URL url = address;
    url.removeFragmentIdentifier();
    auto prefix = SOS2::utf8(url.string()) + '\n';
    forgetCached([&](auto &entry) { return entry.key.starts_with(prefix); });
}

// Clear-Site-Data (https://w3c.github.io/webappsec-clear-site-data/), which
// WebKit's network process applies before a response goes on: what the
// response's origin keeps in the partition of the page that asked. "cache"
// takes, as WebKit's does, all the partition of a top-level origin, else what
// the origin's responses left in it. WebCore clears its prefetches.
OptionSet<ClearSiteDataValue> clearSiteData(const ResourceRequest &request,
                                            const ResourceResponse &response) {
    auto values = parseClearSiteDataHeader(response); // none unless trustworthy
    if (!values.containsAny(
            {ClearSiteDataValue::Cache, ClearSiteDataValue::Cookies, ClearSiteDataValue::Storage}))
        return {};
    auto client = SecurityOriginData::fromURL(response.url());
    auto &firstParty = request.firstPartyForCookies();
    ClientOrigin origin{firstParty.isEmpty() ? client : SecurityOriginData::fromURL(firstParty),
                        client};
    if (values.contains(ClearSiteDataValue::Cache)) {
        bool everything = origin.topOrigin == origin.clientOrigin;
        forgetCached([&](auto &entry) {
            return entry.topOrigin == origin.topOrigin &&
                   (everything || SecurityOriginData::fromURL(entry.response.url()) == client);
        });
        MemoryCache::singleton().removeResourcesWithOrigin(origin);
        if (everything)
            BackForwardCache::singleton().clearEntriesForOrigins({client.securityOrigin()});
    }
    if (values.contains(ClearSiteDataValue::Cookies)) SOS2::clearCookies(response.url());
    if (values.contains(ClearSiteDataValue::Storage)) SOS2::clearStorage(origin);
    return values;
}

// The request's values of the headers a response varies on, or none when it
// varies on everything (Vary: *), which no later request matches.
std::optional<std::vector<std::pair<std::string, std::string>>>
varyingHeaders(const ResourceResponse &response, const SOS2::HTTP::Headers &headers) {
    std::vector<std::pair<std::string, std::string>> values;
    auto vary = headerBytes(response.httpHeaderField(HTTPHeaderName::Vary));
    for (std::string_view rest = vary; !rest.empty();) {
        auto comma = rest.find(',');
        auto name = rest.substr(0, comma);
        rest = comma == rest.npos ? std::string_view() : rest.substr(comma + 1);
        auto first = name.find_first_not_of(" \t");
        if (first == name.npos) continue;
        auto lower =
            SOS2::HTTP::lower(name.substr(first, name.find_last_not_of(" \t") + 1 - first));
        if (lower == "*") return std::nullopt;
        values.emplace_back(lower, SOS2::HTTP::combinedHeader(headers, lower));
    }
    return values;
}

bool isRedirect(const ResourceResponse &response) {
    return isHttpRedirectStatus(response.httpStatusCode()) &&
           response.httpHeaderFields().contains(HTTPHeaderName::Location);
}

// The entry kept for a request, its use now the most recent.
CacheEntry *findCached(const std::string &key, const SOS2::HTTP::Headers &headers) {
    auto wall = WallTime::now();
    auto monotonic = MonotonicTime::now();
    forgetCached([&](auto &entry) {
        return std::abs(((wall - entry.wall) - (monotonic - entry.monotonic)).value()) > 2;
    });
    auto at = std::find_if(cache.begin(), cache.end(), [&](auto &entry) {
        return entry.key == key &&
               std::all_of(entry.varying.begin(), entry.varying.end(), [&](auto &header) {
                   return SOS2::HTTP::combinedHeader(headers, header.first) == header.second;
               });
    });
    if (at == cache.end()) return nullptr;
    cache.splice(cache.end(), cache, at);
    return &cache.back();
}

void storeCached(CacheEntry &&entry) {
    forgetCached([&](auto &kept) { return kept.key == entry.key; });
    cacheBytes += bodySize(entry);
    cache.push_back(WTF::move(entry));
    while (cacheBytes > cacheLimit || cache.size() > cacheEntries) {
        cacheBytes -= bodySize(cache.front());
        cache.pop_front();
    }
}

// Whether a response is kept, as WebKit decides (makeStoreDecision): a
// page's document always, to go back to, and others that can be used again
// or revalidated. Not media, which streams.
bool storable(const ResourceRequest &request, const ResourceResponse &response) {
    int status = response.httpStatusCode();
    if (response.cacheControlContainsNoStore() || status == httpStatus304NotModified) return false;
    if ((request.hasHTTPHeaderField(HTTPHeaderName::Authorization) ||
         request.url().hasCredentials()) &&
        !response.cacheControlContainsPublic())
        return false;
    if (!isStatusCodeCacheableByDefault(status) && !response.expires() &&
        !response.cacheControlMaxAge() && !response.cacheControlContainsPublic())
        return false;
    if (isRedirect(response) && request.url().hasFragmentIdentifier()) return false;
    auto requester = request.requester();
    if (requester == ResourceRequestRequester::Media ||
        startsWithLettersIgnoringASCIICase(response.mimeType(), "video/"_s) ||
        startsWithLettersIgnoringASCIICase(response.mimeType(), "audio/"_s))
        return false;
    if (requester == ResourceRequestRequester::Main) return true;
    return response.hasCacheValidatorFields() ||
           (!response.cacheControlContainsNoCache() &&
            computeFreshnessLifetimeForHTTPFamily(response, WallTime::now()) > 0_s);
}

// Whether an entry answers a request as it is, or must be revalidated first
// (WebKit's responseNeedsRevalidation, without stale-while-revalidate).
bool fresh(const CacheEntry &entry, const ResourceRequest &request) {
    auto directives = parseCacheControlDirectives(request.httpHeaderFields());
    if (directives.noCache || directives.noStore || entry.response.cacheControlContainsNoCache())
        return false;
    if (directives.maxAge && directives.maxAge.value() == 0_s) return false;
    auto age = computeCurrentAge(entry.response, entry.wall);
    auto lifetime = computeFreshnessLifetimeForHTTPFamily(entry.response, entry.wall);
    if (age <= lifetime) {
        if (directives.maxAge && age > directives.maxAge.value()) return false;
        if (directives.minFresh && age + directives.minFresh.value() > lifetime) return false;
    }
    return age - lifetime <= (directives.maxStale ? directives.maxStale.value() : 0_s);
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
    // The cache's key for this request, none when it passes the cache by,
    // and the headers sent, which a response may vary on.
    std::string cacheKey;
    SOS2::HTTP::Headers sentHeaders;
    // What the cache answers with, the entry being revalidated, and the
    // response being kept with its body so far.
    std::optional<CacheEntry> cached, revalidating, saving;
    Vector<uint8_t> savedBody;
    // A response waiting for the bytes that tell its type, and those bytes.
    std::optional<ResourceResponse> sniffing;
    std::vector<uint8_t> held;
    // Why an approved redirect cannot be followed (follow).
    String refusedRedirect;
    // The redirects followed, and one waiting for WebCore's approval: its
    // response and the request that would follow it.
    unsigned redirects = 0;
    std::optional<std::pair<ResourceResponse, ResourceRequest>> pendingRedirect;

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
        revalidating.reset();
        saving.reset();
        savedBody.clear();
        sniffing.reset();
        held.clear();
        pendingRedirect.reset();
    }

    void fail(const String &message, int code = 1) {
        stop();
        if (handle->client())
            handle->client()->didFail(handle, {"SOS2Network"_s, code, request.url(), message});
    }

    // A keepalive load cancelled before its response came: its request goes
    // out all the same, started now if it was not yet, and so does the next
    // request of a redirect that waits for WebCore's approval, which no page
    // will give, if the orphans would follow it (OrphanRedirects).
    void orphan(const OrphanRedirects &orphanRules) {
        if (cancelled || cached || receivedResponse || sniffing || !refusedRedirect.isNull())
            return;
        if (transport) {
            orphans().add(std::exchange(transport, nullptr), started.value_or(MonotonicTime::now()),
                          request, crossSiteRedirect, orphanRules, redirects);
            --activeLoads;
        } else if (!waiting) sendOrphaned(request, crossSiteRedirect, orphanRules, redirects);
        else if (pendingRedirect && orphanRules.follow && redirects <= SOS2::maximumRedirects) {
            auto rules = orphanRules;
            auto [response, next] = *std::exchange(pendingRedirect, std::nullopt);
            if (mayFollow(rules, request, response, next))
                sendOrphaned(next, crossSiteRedirect, rules, redirects);
        }
    }

    bool begin() {
        auto native = nativeRequest(request, crossSiteRedirect);
        if (!native) {
            fail(native.error());
            return false;
        }
        cacheKey.clear();
        revalidating.reset();
        auto policy = request.cachePolicy();
        if (native->method != "GET" && native->method != "HEAD") forgetAddress(request.url());
        else if (native->method == "GET" && !request.httpBody() &&
                 policy != ResourceRequestCachePolicy::DoNotUseAnyCache &&
                 !request.isConditional() && !request.hasHTTPHeaderField(HTTPHeaderName::Range) &&
                 !request.hasHTTPHeaderField(HTTPHeaderName::Authorization) &&
                 !request.url().hasCredentials()) {
            cacheKey = keyFor(request);
            auto *entry = policy == ResourceRequestCachePolicy::ReloadIgnoringCacheData
                              ? nullptr
                              : findCached(cacheKey, native->headers);
            // A redirect kept for an address is not one for that address
            // with a fragment (NetworkCache).
            if (entry && isRedirect(entry->response) && request.url().hasFragmentIdentifier())
                entry = nullptr;
            if (entry) {
                // History navigations and fetch's force-cache and
                // only-if-cached take an entry however old it is.
                if (policy == ResourceRequestCachePolicy::ReturnCacheDataElseLoad ||
                    policy == ResourceRequestCachePolicy::ReturnCacheDataDontLoad ||
                    fresh(*entry, request)) {
                    answer(*entry, ResourceResponse::Source::MemoryCache);
                    return true;
                }
                // A stale redirect is fetched again, as WebKit does.
                if (!isRedirect(entry->response) && entry->response.hasCacheValidatorFields()) {
                    auto tag = entry->response.httpHeaderField(HTTPHeaderName::ETag);
                    auto modified = entry->response.httpHeaderField(HTTPHeaderName::LastModified);
                    if (!tag.isEmpty())
                        native->headers.emplace_back("If-None-Match", headerBytes(tag));
                    if (!modified.isEmpty())
                        native->headers.emplace_back("If-Modified-Since", headerBytes(modified));
                    revalidating = *entry;
                }
            }
            sentHeaders = native->headers;
        }
        if (policy == ResourceRequestCachePolicy::ReturnCacheDataDontLoad) {
            fail("No cached response"_s);
            return false;
        }
        receivedResponse = false;
        transport = std::make_unique<SOS2::HTTP::Fetch>(WTF::move(*native));
        ++activeLoads;
        return true;
    }

    // The cache's answer, the response with its age (RFC 9111 5.1).
    void answer(const CacheEntry &entry, ResourceResponse::Source source) {
        cached = entry;
        cached->response.setSource(source);
        auto age = std::max(computeCurrentAge(entry.response, entry.wall).value(), 0.0);
        cached->response.setHTTPHeaderField(HTTPHeaderName::Age,
                                            String::number(static_cast<uint64_t>(age)));
        receivedResponse = false;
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

    // A redirect, from the network or the cache. WebCore applies fetch's
    // redirect mode, CORS, CSP, mixed content and referrer policy before it
    // approves the new request: none is followed here, and HTTPS may lead to
    // HTTP, as in other browsers. A target this load will not follow (one
    // allowed() refuses) still goes to WebCore, as a redirect to this same
    // URL: its manual mode makes it an opaque redirect and its error mode an
    // error, as fetch's redirect modes do, and a load that would follow it
    // fails once approved.
    void follow(ResourceResponse &&response, std::string location) {
        auto next = redirectRequest(request, response, location, crossSiteRedirect);
        String refusal;
        if (!next) {
            refusal = next.error();
            next = request;
        } else if (!protocolHostAndPortAreEqual(request.url(), next->url()))
            handle->markAsHavingCrossOriginRedirect();
        handle->incrementRedirectCount();
        ++redirects;
        waiting = true;
        releaseTransport();
        if (refusal.isNull()) pendingRedirect = {response, *next};
        handle->client()->willSendRequestAsync(
            handle, WTF::move(*next), WTF::move(response),
            [self = shared_from_this(),
             refusal = WTF::move(refusal)](ResourceRequest &&approved) mutable {
                self->pendingRedirect.reset();
                if (self->cancelled) return;
                if (approved.isNull()) {
                    self->stop();
                    return;
                }
                if (!refusal.isNull()) self->refusedRedirect = WTF::move(refusal);
                else {
                    self->request = WTF::move(approved);
                    // A service worker may take the new request instead.
                    if (SOS2::serviceWorkerMayTakeRedirect(
                            *self->handle, [self](ResourceRequest &&next) {
                                if (self->cancelled) return;
                                self->request = WTF::move(next);
                                self->waiting = false;
                            }))
                        return;
                }
                self->waiting = false;
            });
    }

    void finish() {
        cancelled = true;
        timer.stop();
        NetworkLoadMetrics metrics;
        metrics.complete = true;
        handle->client()->didFinishLoading(handle, metrics);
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
        if (!refusedRedirect.isNull()) {
            fail(refusedRedirect);
            return;
        }
        if (!transport && !cached) {
            if (activeLoads >= 6) return;
            if (!begin()) return;
            if (!started) started = MonotonicTime::now();
        }
        if (cached) {
            if (isRedirect(cached->response)) {
                auto response = std::exchange(cached, std::nullopt)->response;
                auto location = headerBytes(response.httpHeaderField(HTTPHeaderName::Location));
                handle->checkTAO(response);
                follow(WTF::move(response), WTF::move(location));
                return;
            }
            if (!receivedResponse) {
                handle->checkTAO(cached->response);
                respond(ResourceResponse(cached->response));
                return;
            }
            auto body = std::exchange(cached, std::nullopt)->body;
            if (body && body->size())
                handle->client()->didReceiveBuffer(handle, *body, body->size());
            if (cancelled || !handle->client()) return;
            finish();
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
                    if (chunk.size() > cacheEntryLimit - savedBody.size()) {
                        saving.reset();
                        savedBody.clear();
                    } else savedBody.append(std::span<const uint8_t>(chunk.data(), chunk.size()));
                }
                Vector<uint8_t> bytes;
                bytes.append(std::span<const uint8_t>(chunk.data(), chunk.size()));
                auto data = SharedBuffer::create(WTF::move(bytes));
                handle->client()->didReceiveBuffer(handle, data.get(), data->size());
                if (cancelled || !handle->client()) return;
            }
            if (transport->done()) {
                // Only whole, decoded bodies are kept, aged from now.
                if (saving) {
                    saving->body = SharedBuffer::create(WTF::move(savedBody));
                    saving->wall = WallTime::now();
                    saving->monotonic = MonotonicTime::now();
                    storeCached(*std::exchange(saving, std::nullopt));
                }
                releaseTransport();
                finish();
            }
            return;
        }
        if (!transport->headersReady()) return;
        auto &result = transport->response();
        auto response = makeResponse(request, result, crossSiteRedirect);
        auto cleared = clearSiteData(request, response);
        if (revalidating && result.status == httpStatus304NotModified) {
            // What was kept is still good, with the headers the 304 updates
            // (RFC 9111 4.3.4).
            auto entry = *std::exchange(revalidating, std::nullopt);
            updateResponseHeadersAfterRevalidation(entry.response, response);
            entry.wall = WallTime::now();
            entry.monotonic = MonotonicTime::now();
            releaseTransport();
            answer(entry, ResourceResponse::Source::MemoryCacheAfterValidation);
            if (!cleared.contains(ClearSiteDataValue::Cache)) {
                if (auto varying = varyingHeaders(entry.response, sentHeaders)) {
                    entry.varying = WTF::move(*varying);
                    storeCached(WTF::move(entry));
                } else {
                    forgetCached([&](auto &kept) { return kept.key == entry.key; });
                }
            }
            return;
        }
        revalidating.reset();
        if (!cacheKey.empty()) {
            // A new response replaces what was kept, kept itself or not.
            forgetCached([&](auto &entry) { return entry.key == cacheKey; });
            if (storable(request, response)) {
                if (auto varying = varyingHeaders(response, sentHeaders))
                    saving = CacheEntry{cacheKey, partitionOriginFor(request), response, nullptr,
                                        WTF::move(*varying)};
            }
        }
        handle->checkTAO(response);
        if (isRedirect(result)) {
            if (saving) storeCached(*std::exchange(saving, std::nullopt));
            follow(WTF::move(response), result.header("location"));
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
        auto load = at->second;
        loads.erase(at);
        if (auto *keep = keptAlive(*this)) load->orphan(keep->redirects);
        load->stop();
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
// than GET or HEAD makes stale. data: URLs and the browser's own pages never come
// here (web_platform.cpp).
static bool runSynchronousPreflight(const ResourceRequest &target, const HTTPHeaderMap &headers,
                                    SecurityOrigin &origin, SecurityOrigin &topOrigin,
                                    StoredCredentialsPolicy policy, MonotonicTime deadline) {
    ResourceRequest preflightTarget = target;
    preflightTarget.setHTTPHeaderFields(headers);
    auto preflightReq =
        createAccessControlPreflightRequest(preflightTarget, origin, target.httpReferrer(), true);
    auto native = nativeRequest(preflightReq, false);
    if (!native) return false;
    SOS2::HTTP::Fetch transport(WTF::move(*native));
    for (;;) {
        transport.poll();
        if (transport.headersReady()) break;
        if (!transport.error().empty() || MonotonicTime::now() > deadline) return false;
        struct timespec pause = {0, 1000000};
        nanosleep(&pause, nullptr);
    }
    auto &result = transport.response();
    if (isRedirect(result)) return false;
    auto preflightResponse = makeResponse(preflightReq, result, false);
    return !!validatePreflightResponse(PAL::SessionID::defaultSessionID(), preflightTarget,
                                       preflightResponse, policy, topOrigin, origin, nullptr);
}

static void runSynchronousLoad(const ResourceRequest &firstRequest,
                               StoredCredentialsPolicy defaultCredentials,
                               const FetchOptions *options, SecurityOrigin *initialOrigin,
                               SecurityOrigin *topOrigin, ContentSecurityPolicy *csp,
                               const CrossOriginEmbedderPolicy &coep,
                               const HTTPHeaderMap *originalHeaders, ResourceError &error,
                               ResourceResponse &response, Vector<uint8_t> &data) {
    ResourceRequest request = firstRequest;
    RefPtr<SecurityOrigin> origin = initialOrigin;
    RefPtr<SecurityOrigin> corpOrigin = initialOrigin;
    bool secureContext = origin && origin->isPotentiallyTrustworthy();
    auto mode = options ? options->mode : FetchOptions::Mode::Cors;
    auto credMode = options ? options->credentials
                            : (defaultCredentials == StoredCredentialsPolicy::Use
                                   ? FetchOptions::Credentials::Include
                                   : FetchOptions::Credentials::SameOrigin);
    auto corsCredentials = credMode == FetchOptions::Credentials::Include
                               ? StoredCredentialsPolicy::Use
                               : StoredCredentialsPolicy::DoNotUse;
    if (corpOrigin && mode == FetchOptions::Mode::NoCors &&
        coep.value == CrossOriginEmbedderPolicyValue::Credentialless &&
        !corpOrigin->isSameOriginAs(SecurityOrigin::create(request.url())))
        request.setAllowCookies(false);
    auto checkCORP = [&](const ResourceRequest &req,
                         const ResourceResponse &resp) -> std::optional<ResourceError> {
        if (!corpOrigin || mode != FetchOptions::Mode::NoCors || req.url().protocolIsData())
            return std::nullopt;
        auto &patterns = OriginAccessPatternsForWebProcess::singleton();
        if (auto corpError = validateCrossOriginResourcePolicy(
                CrossOriginEmbedderPolicyValue::UnsafeNone, *corpOrigin, req.url(), resp,
                ForNavigation::No, patterns))
            return corpError;
        auto policyValue = coep.value;
        if (req.allowCookies() && policyValue == CrossOriginEmbedderPolicyValue::Credentialless)
            policyValue = CrossOriginEmbedderPolicyValue::RequireCORP;
        if (isCompatibleWithCrossOriginIsolation(policyValue))
            return validateCrossOriginResourcePolicy(policyValue, *corpOrigin, req.url(), resp,
                                                     ForNavigation::No, patterns);
        return std::nullopt;
    };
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
        if (native->method != "GET" && native->method != "HEAD") forgetAddress(request.url());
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
        clearSiteData(request, response);
        if (auto corpError = checkCORP(request, response))
            return failWith(corpError->localizedDescription());
        if (!isRedirect(result)) {
            if (origin && mode == FetchOptions::Mode::Cors &&
                !origin->isSameOriginAs(SecurityOrigin::create(request.url())) &&
                !passesAccessControlCheck(response, corsCredentials, *origin, nullptr))
                return failWith("Cross-origin response denied by CORS"_s);
            // Every byte, without an error: done() is true for a failed load too.
            wait([&] {
                auto chunk = transport.takeData();
                data.append(std::span<const uint8_t>(chunk.data(), chunk.size()));
                return transport.done() && transport.error().empty();
            });
            return;
        }
        if (options && options->redirect == FetchOptions::Redirect::Error)
            return failWith("Redirect not allowed"_s);
        if (options && options->redirect == FetchOptions::Redirect::Manual) return;
        if (redirects == SOS2::maximumRedirects) return failWith("Too many redirects"_s);
        auto next =
            redirectRequest(request, response, result.header("location"), crossSiteRedirect);
        if (!next) return failWith(next.error());
        if (secureContext && !SecurityOrigin::create(next->url())->isPotentiallyTrustworthy())
            return failWith("Blocked mixed content redirect"_s);
        if (csp) {
            auto redirected = ContentSecurityPolicy::RedirectResponseReceived::Yes;
            bool allowedByCSP = true;
            auto dest = options ? options->destination : FetchOptions::Destination::EmptyString;
            switch (dest) {
                case FetchOptions::Destination::Script:
                case FetchOptions::Destination::Worker:
                case FetchOptions::Destination::Sharedworker:
                case FetchOptions::Destination::Serviceworker:
                    allowedByCSP = csp->allowScriptFromSource(next->url(), std::nullopt, redirected,
                                                              firstRequest.url());
                    break;
                case FetchOptions::Destination::Font:
                    allowedByCSP = csp->allowFontFromSource(next->url(), std::nullopt, redirected,
                                                            firstRequest.url());
                    break;
                case FetchOptions::Destination::Style:
                    allowedByCSP = csp->allowStyleFromSource(next->url(), std::nullopt, redirected,
                                                             firstRequest.url());
                    break;
                case FetchOptions::Destination::Image:
                    allowedByCSP = csp->allowImageFromSource(next->url(), std::nullopt, redirected,
                                                             firstRequest.url());
                    break;
                case FetchOptions::Destination::Audio:
                case FetchOptions::Destination::Video:
                case FetchOptions::Destination::Track:
                    allowedByCSP = csp->allowMediaFromSource(next->url(), std::nullopt, redirected,
                                                             firstRequest.url());
                    break;
                default:
                    allowedByCSP = csp->allowConnectToSource(next->url(), std::nullopt, redirected,
                                                             firstRequest.url());
                    break;
            }
            if (!allowedByCSP) return failWith("Blocked by Content Security Policy"_s);
        }
        if (origin) {
            bool wasCrossOrigin = !origin->isSameOriginAs(SecurityOrigin::create(request.url()));
            bool nextSameOrigin = origin->isSameOriginAs(SecurityOrigin::create(next->url()));
            if (credMode == FetchOptions::Credentials::Omit ||
                (credMode == FetchOptions::Credentials::SameOrigin && !nextSameOrigin) ||
                (mode == FetchOptions::Mode::NoCors && !nextSameOrigin &&
                 coep.value == CrossOriginEmbedderPolicyValue::Credentialless))
                next->setAllowCookies(false);
            if (mode == FetchOptions::Mode::SameOrigin && !nextSameOrigin)
                return failWith("Cross-origin redirect blocked"_s);
            if (mode == FetchOptions::Mode::Cors) {
                if ((wasCrossOrigin || !nextSameOrigin) &&
                    !validateCrossOriginRedirectionURL(next->url()).isNull())
                    return failWith("Redirect target contains credentials"_s);
                if (wasCrossOrigin) {
                    if (!passesAccessControlCheck(response, corsCredentials, *origin, nullptr))
                        return failWith("Cross-origin redirect denied by CORS"_s);
                    if (!protocolHostAndPortAreEqual(request.url(), next->url())) {
                        origin = SecurityOrigin::createOpaque();
                        next->setHTTPOrigin(origin->toString());
                        nextSameOrigin = false;
                        if (credMode == FetchOptions::Credentials::SameOrigin)
                            next->setAllowCookies(false);
                    }
                } else if (!nextSameOrigin) next->setHTTPOrigin(origin->toString());
                if (!nextSameOrigin) {
                    ResourceRequest cleaned = *next;
                    if (!originalHeaders) cleanHTTPRequestHeadersForAccessControl(cleaned, {});
                    const auto &headersToCheck =
                        originalHeaders ? *originalHeaders : cleaned.httpHeaderFields();
                    if (!isSimpleCrossOriginAccessRequest(next->httpMethod(), headersToCheck) &&
                        !runSynchronousPreflight(*next, headersToCheck, *origin,
                                                 topOrigin ? *topOrigin : *origin, corsCredentials,
                                                 deadline))
                        return failWith("CORS preflight failed"_s);
                }
            }
        }
        request = WTF::move(*next);
    }
}

void ResourceHandle::platformLoadResourceSynchronously(
    NetworkingContext *, const ResourceRequest &firstRequest,
    StoredCredentialsPolicy storedCredentialsPolicy, SecurityOrigin *origin, ResourceError &error,
    ResourceResponse &response, Vector<uint8_t> &data) {
    runSynchronousLoad(firstRequest, storedCredentialsPolicy, nullptr, origin, origin, nullptr, {},
                       nullptr, error, response, data);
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

std::shared_ptr<ContentSecurityPolicy> snapshotCSP(Document *document) {
    if (!document || !document->contentSecurityPolicy()) return nullptr;
    auto snapshot = std::make_shared<ContentSecurityPolicy>(URL(document->url()), nullptr, nullptr);
    snapshot->updateSourceSelf(document->securityOrigin());
    snapshot->copyStateFrom(document->contentSecurityPolicy());
    return snapshot;
}

void trackKeepalive(SubresourceLoader &loader) {
    keepaliveLoaders.removeAllMatching([](auto &load) { return !load.loader; });
    auto *document = loader.frame() ? loader.frame()->document() : nullptr;
    keepaliveLoaders.append(
        {WeakPtr<ResourceLoader>{loader},
         orphanRedirects(loader.options(), loader.origin(), loader.request().url(),
                         snapshotCSP(document))});
}

bool addressAllowed(const URL &url) { return allowed(url); }

void sendKeptAlive(const ResourceRequest &request, const ResourceLoaderOptions &options,
                   SecurityOrigin &origin, std::shared_ptr<ContentSecurityPolicy> csp) {
    sendOrphaned(request, false, orphanRedirects(options, &origin, request.url(), WTF::move(csp)));
}

void sendIfKeptAlive(ResourceLoader &loader) {
    for (auto &load : keepaliveLoaders)
        if (load.loader.get() == &loader) {
            sendOrphaned(loader.request(), false, load.redirects);
            return;
        }
}

void loadResourceSynchronously(FrameLoader &frameLoader, const ResourceRequest &request,
                               ClientCredentialPolicy credentialPolicy,
                               const FetchOptions &options, const HTTPHeaderMap &originalHeaders,
                               ResourceError &error, ResourceResponse &response,
                               Vector<uint8_t> &data) {
    RefPtr document = frameLoader.frame().document();
    RefPtr origin = document ? &document->securityOrigin() : nullptr;
    RefPtr<SecurityOrigin> topOrigin = document ? &document->topOrigin() : origin.get();
    auto *csp = document ? document->contentSecurityPolicy() : nullptr;
    auto coep = document ? document->crossOriginEmbedderPolicy() : CrossOriginEmbedderPolicy{};
    auto credentials = (credentialPolicy == ClientCredentialPolicy::MayAskClientForCredentials ||
                        options.credentials == FetchOptions::Credentials::Include)
                           ? StoredCredentialsPolicy::Use
                           : StoredCredentialsPolicy::DoNotUse;
    WebCore::runSynchronousLoad(request, credentials, &options, origin.get(), topOrigin.get(), csp,
                                coep, &originalHeaders, error, response, data);
}

bool takeNetworkLoad(ResourceHandle &handle, std::unique_ptr<HTTP::Fetch> &transport,
                     std::vector<uint8_t> &held) {
    auto at = loads.find(&handle);
    if (at == loads.end()) return false;
    auto load = at->second;
    loads.erase(at);
    if (load->cached) {
        if (auto &body = load->cached->body) held.assign(body->span().begin(), body->span().end());
    } else {
        held = std::exchange(load->held, {});
        // The download's from now on.
        if ((transport = std::exchange(load->transport, nullptr))) --activeLoads;
    }
    load->stop();
    return true;
}

namespace {
// A beacon's or ping's CORS preflight: an OPTIONS request the network sends
// as any other load, its answer checked as WebKit's network process checks a
// ping load's (NetworkCORSPreflightChecker): not redirected, an ok status,
// and headers that allow the request's origin, method and the headers asked
// for.
class Preflight final : public ResourceHandleClient {
    WTF_DEPRECATED_MAKE_FAST_ALLOCATED(Preflight);

public:
    Preflight(const ResourceRequest &request, const HTTPHeaderMap &headers, SecurityOrigin &origin,
              SecurityOrigin &topOrigin, StoredCredentialsPolicy policy,
              CompletionHandler<void(bool)> &&completion)
        : request(request), referrer(request.httpReferrer()), origin(origin),
          topOrigin(topOrigin), policy(policy), completion(WTF::move(completion)) {
        this->request.setHTTPHeaderFields(headers);
    }

    void start() {
        handle = ResourceHandle::create(
            nullptr, createAccessControlPreflightRequest(request, origin, referrer, true), this,
            false, false, ContentEncodingSniffingPolicy::Default, origin.copyRef(), false);
        if (!handle) finish(false);
    }

private:
    void willSendRequestAsync(ResourceHandle *, ResourceRequest &&, ResourceResponse &&,
                              CompletionHandler<void(ResourceRequest &&)> &&next) final {
        next({});
        finish(false);
    }

    void didReceiveResponseAsync(ResourceHandle *, ResourceResponse &&response,
                                 CompletionHandler<void()> &&next) final {
        bool allowed = !!validatePreflightResponse(PAL::SessionID::defaultSessionID(), request,
                                                   response, policy, topOrigin, origin, nullptr);
        next();
        finish(allowed);
    }

    void didFail(ResourceHandle *, const ResourceError &) final { finish(false); }

    // Once, and the client goes on the event loop's next turn: the handle may
    // be calling it.
    void finish(bool allowed) {
        if (!completion) return;
        if (handle) handle->cancel();
        std::exchange(completion, nullptr)(allowed);
        RunLoop::mainSingleton().dispatch([this] { delete this; });
    }

    ResourceRequest request; // with the headers asked for
    String referrer;
    Ref<SecurityOrigin> origin, topOrigin;
    StoredCredentialsPolicy policy;
    CompletionHandler<void(bool)> completion;
    RefPtr<ResourceHandle> handle;
};
}

void preflight(const ResourceRequest &request, const HTTPHeaderMap &headers,
               SecurityOrigin &origin, SecurityOrigin &topOrigin, StoredCredentialsPolicy policy,
               CompletionHandler<void(bool)> &&completion) {
    (new Preflight(request, headers, origin, topOrigin, policy, WTF::move(completion)))->start();
}

namespace {
class NativeSocketProvider final : public SocketProvider {
public:
    RefPtr<ThreadableWebSocketChannel> createWebSocketChannel(Document &document,
                                                              WebSocketChannelClient &client,
                                                              IsInitiatedByDedicatedWorker) final {
        return SOS2::createWebSocketChannel(document, client);
    }

    std::pair<RefPtr<WebTransportSession>, Ref<WebTransportSessionPromise>>
    initializeWebTransportSession(ScriptExecutionContext &, WebTransportSessionClient &,
                                  const URL &, const WebTransportOptions &) final {
        return {nullptr, WebTransportSessionPromise::createAndReject()};
    }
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
