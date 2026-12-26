#include "config.h"
#include "requests.h"
#include "browser/storage/storage.h"
#include <WebCore/BlobData.h>
#include <WebCore/DNS.h>
#include <WebCore/FormData.h>
#include <WebCore/HTTPHeaderNames.h>
#include <WebCore/HTTPParsers.h>
#include <WebCore/HTTPStatusCodes.h>
#include <WebCore/SecurityOrigin.h>
#include <wtf/ASCIICType.h>
#include <wtf/FileHandle.h>
#include <wtf/FileSystem.h>
#include <wtf/text/Base64.h>
#include <wtf/text/CString.h>
#include <algorithm>
#include <span>

namespace SOS2 {
using namespace WebCore;

namespace {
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
    if (length > HTTP::maximumBody - at) return false;
    body.resize(at + length);
    for (auto rest = std::span(body).subspan(at); !rest.empty();) {
        auto read = file.read(rest);
        if (!read || !*read) return false;
        rest = rest.subspan(*read);
    }
    return true;
}
}

bool addressAllowed(const URL &url) {
    // A fully qualified name, with one trailing dot, is the same host.
    auto host = url.host();
    if (host.endsWith('.')) host = host.left(host.length() - 1);
    return url.isValid() && url.protocolIsInHTTPFamily() &&
           !host.endsWithIgnoringASCIICase(".sos2.local"_s) &&
           url.viewWithoutFragmentIdentifier().length() <= 8192 &&
           portAllowed(url) && !isIPAddressDisallowed(url);
}

std::string headerBytes(const String &value) {
    auto latin1 = value.latin1();
    return {latin1.data(), latin1.length()};
}

Expected<HTTP::Request, String> nativeRequest(const ResourceRequest &request,
                                              bool crossSiteRedirect) {
    if (!addressAllowed(request.url())) return makeUnexpected("Unsupported network URL"_s);
    HTTP::Request native;
    auto &url = request.url();
    native.tls = url.protocolIs("https"_s);
    native.host = utf8(url.host().toString());
    native.port = url.port().value_or(native.tls ? 443 : 80);
    native.method = utf8(request.httpMethod());
    native.target = utf8(url.path().toString());
    if (native.target.empty()) native.target = "/";
    if (url.hasQuery()) native.target += "?" + utf8(url.query().toString());
    // EventSource's Last-Event-ID is text, which its standard sends as UTF-8.
    for (auto &header : request.httpHeaderFields())
        if (!equalIgnoringASCIICase(header.key, "Cookie"_s))
            native.headers.emplace_back(utf8(header.key),
                                        header.keyAsHTTPHeaderName == HTTPHeaderName::LastEventID
                                            ? utf8(header.value)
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
        auto pair = makeString(url.user(), ':', url.password()).utf8();
        native.headers.emplace_back(
            "Authorization", "Basic " + utf8(base64EncodeToString(asBytes(pair.span()))));
    }
    auto cookies = requestCookies(request, crossSiteRedirect);
    if (!cookies.empty()) native.headers.emplace_back("Cookie", std::move(cookies));
    if (RefPtr body = request.httpBody()) {
        // Blobs are measured where they are kept, before any is read.
        auto length = body->lengthInBytes();
        if (length > HTTP::maximumBody)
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

ResourceResponse makeResponse(const ResourceRequest &request, const HTTP::Response &result,
                              bool crossSiteRedirect) {
    // Each Set-Cookie is independent: commas can be part of an Expires date.
    for (auto &header : result.headers)
        if (header.first == "set-cookie")
            responseCookie(request, header.second, crossSiteRedirect);
    auto type = headerText(result.header("content-type"));
    String mime = extractMIMETypeFromMediaType(type);
    if (mime.isEmpty()) mime = "application/octet-stream"_s;
    // The user name and password sent are the request's alone.
    URL url = request.url();
    url.removeCredentials();
    ResourceResponse response(WTF::move(url), WTF::move(mime), result.length(),
                              extractCharsetFromMediaType(type).toString());
    response.setHTTPStatusCode(result.status);
    response.setHTTPStatusText(headerText(result.reason));
    response.setHTTPVersion(result.http2 ? "HTTP/2"_s : "HTTP/1.1"_s);
    response.setSource(ResourceResponse::Source::Network);
    for (auto &h : result.headers)
        response.addHTTPHeaderField(headerText(h.first), headerText(h.second));
    return response;
}

Expected<ResourceRequest, String> redirectRequest(const ResourceRequest &request,
                                                  const ResourceResponse &response,
                                                  bool &crossSiteRedirect) {
    auto location = headerBytes(response.httpHeaderField(HTTPHeaderName::Location));
    // An empty Location names no address, as WebCore reads it
    // (ResourceRequest::redirectedRequest): following it fails.
    if (location.empty()) return makeUnexpected("Redirect without an address"_s);
    URL target(request.url(), locationText(location));
    // One that names no fragment keeps the request's (Fetch's location URL).
    if (!target.hasFragmentIdentifier() && request.url().hasFragmentIdentifier())
        target.setFragmentIdentifier(request.url().fragmentIdentifier());
    if (!addressAllowed(target)) return makeUnexpected("Unsafe redirect target"_s);
    crossSiteRedirect = crossSiteRedirect || differentCookieSites(request.url(), target);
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

bool isRedirect(const ResourceResponse &response) {
    return isHttpRedirectStatus(response.httpStatusCode()) &&
           response.httpHeaderFields().contains(HTTPHeaderName::Location);
}
}
