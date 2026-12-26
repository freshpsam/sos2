#include "config.h"
#include "synchronous.h"
#include "http_cache.h"
#include "requests.h"
#include <WebCore/ContentSecurityPolicy.h>
#include <WebCore/CrossOriginAccessControl.h>
#include <WebCore/CrossOriginEmbedderPolicy.h>
#include <WebCore/Document.h>
#include <WebCore/FetchOptions.h>
#include <WebCore/FrameLoader.h>
#include <WebCore/LocalFrame.h>
#include <WebCore/LocalFrameInlines.h>
#include <WebCore/OriginAccessPatterns.h>
#include <WebCore/ResourceError.h>
#include <WebCore/ResourceResponse.h>
#include <WebCore/SecurityOrigin.h>
#include <pal/SessionID.h>
#include <span>
#include <unistd.h>

namespace SOS2 {
using namespace WebCore;

namespace {
// Waits until ready says so, looking every millisecond at what the network
// thread has. A null string then, else why the transport failed or that the
// time is up.
template <typename Ready>
String waitFor(HTTP::Fetch &transport, MonotonicTime deadline, const Ready &ready) {
    for (;;) {
        transport.poll();
        if (ready()) return {};
        if (!transport.error().empty()) return String::fromUTF8(transport.error());
        if (MonotonicTime::now() > deadline) return "Resource load timed out"_s;
        usleep(1000);
    }
}

// The CORS preflight of the request a synchronous load's redirect leads to.
bool preflightSynchronously(ResourceRequest request, const HTTPHeaderMap &headers,
                            SecurityOrigin &origin, SecurityOrigin &topOrigin,
                            StoredCredentialsPolicy policy, MonotonicTime deadline) {
    auto referrer = request.httpReferrer(); // a header too
    request.setHTTPHeaderFields(headers);
    auto preflight = createAccessControlPreflightRequest(request, origin, referrer, true);
    auto native = nativeRequest(preflight, false);
    if (!native) return false;
    HTTP::Fetch transport(WTF::move(*native));
    if (!waitFor(transport, deadline, [&] { return transport.headersReady(); }).isNull())
        return false;
    auto response = makeResponse(preflight, transport.response(), false);
    return !isRedirect(response) &&
           validatePreflightResponse(PAL::SessionID::defaultSessionID(), request, response, policy,
                                     topOrigin, origin, nullptr);
}
}

// A load the page waits for: the main thread does nothing else until it ends,
// for as long as any load may take (the standard gives a synchronous
// XMLHttpRequest no timeout, xhr/sync-no-timeout, so the 10 s FrameLoader asks
// for is not kept). XMLHttpRequest asks in cors mode, its preflight in no-cors
// mode without credentials, and an XML document's external entities in
// same-origin mode. All follow redirects, here; WebCore then checks where they
// led as it checks the response (DocumentThreadableLoader). Nothing is sniffed,
// and the cache is left alone but for what a method other than GET or HEAD
// makes stale.
void loadResourceSynchronously(FrameLoader &frameLoader, const ResourceRequest &firstRequest,
                               const FetchOptions &options, const HTTPHeaderMap &originalHeaders,
                               ResourceError &error, ResourceResponse &response,
                               Vector<uint8_t> &data) {
    Ref document = *frameLoader.frame().document();
    Ref<SecurityOrigin> documentOrigin = document->securityOrigin();
    Ref<SecurityOrigin> origin = documentOrigin; // opaque once another origin redirects on
    bool cors = options.mode == FetchOptions::Mode::Cors;
    auto credentials = options.credentials == FetchOptions::Credentials::Include
                           ? StoredCredentialsPolicy::Use
                           : StoredCredentialsPolicy::DoNotUse;
    ResourceRequest request = firstRequest;
    auto failWith = [&](const String &message) {
        error = {"SOS2Network"_s, 1, request.url(), message};
        response = {};
        data.clear();
    };
    auto crossOrigin = [&](const URL &url) {
        return !origin->isSameOriginAs(SecurityOrigin::create(url));
    };
    auto deadline = MonotonicTime::now() + loadTimeout;
    bool crossSiteRedirect = false;
    data.clear();
    for (unsigned redirects = 0;; ++redirects) {
        auto native = nativeRequest(request, crossSiteRedirect);
        if (!native) return failWith(native.error());
        if (native->method != "GET" && native->method != "HEAD") forgetAddress(request.url());
        HTTP::Fetch transport(WTF::move(*native));
        // Headers that came with an error in their body's first bytes still
        // count: a redirect is followed, as an asynchronous load does.
        auto failure = waitFor(transport, deadline, [&] { return transport.headersReady(); });
        if (!failure.isNull()) return failWith(failure);
        response = makeResponse(request, transport.response(), crossSiteRedirect);
        clearSiteData(request, response);
        if (options.mode == FetchOptions::Mode::NoCors)
            if (auto refused = validateCrossOriginResourcePolicy(
                    document->crossOriginEmbedderPolicy().value, documentOrigin, request.url(),
                    response, ForNavigation::No, OriginAccessPatternsForWebProcess::singleton()))
                return failWith(refused->localizedDescription());
        bool checked = cors && crossOrigin(request.url());
        bool denied = checked && !passesAccessControlCheck(response, credentials, origin, nullptr);
        if (!isRedirect(response)) {
            if (denied) return failWith("Cross-origin response denied by CORS"_s);
            // Every byte, without an error: done() is true for a failed load too.
            failure = waitFor(transport, deadline, [&] {
                data.append(std::span<const uint8_t>(transport.takeData()));
                return transport.done() && transport.error().empty();
            });
            if (!failure.isNull()) failWith(failure);
            return;
        }
        if (redirects == maximumRedirects) return failWith("Too many redirects"_s);
        auto next = redirectRequest(request, response, crossSiteRedirect);
        if (!next) return failWith(next.error());
        auto &url = next->url();
        if (documentOrigin->isPotentiallyTrustworthy() &&
            !SecurityOrigin::create(url)->isPotentiallyTrustworthy())
            return failWith("Blocked mixed content redirect"_s);
        if (!document->contentSecurityPolicy()->allowConnectToSource(
                url, std::nullopt, ContentSecurityPolicy::RedirectResponseReceived::Yes,
                firstRequest.url()))
            return failWith("Blocked by Content Security Policy"_s);
        if (cors && (checked || crossOrigin(url)) &&
            !validateCrossOriginRedirectionURL(url).isNull())
            return failWith("Redirect target contains credentials"_s);
        if (denied) return failWith("Cross-origin redirect denied by CORS"_s);
        if (checked && !protocolHostAndPortAreEqual(request.url(), url))
            origin = SecurityOrigin::createOpaque();
        if (crossOrigin(url)) {
            if (options.mode == FetchOptions::Mode::SameOrigin)
                return failWith("Cross-origin redirect blocked"_s);
            if (credentials == StoredCredentialsPolicy::DoNotUse) next->setAllowCookies(false);
            if (cors) {
                next->setHTTPOrigin(origin->toString());
                if (!isSimpleCrossOriginAccessRequest(next->httpMethod(), originalHeaders) &&
                    !preflightSynchronously(*next, originalHeaders, origin, document->topOrigin(),
                                            credentials, deadline))
                    return failWith("CORS preflight failed"_s);
            }
        }
        request = WTF::move(*next);
    }
}
}
