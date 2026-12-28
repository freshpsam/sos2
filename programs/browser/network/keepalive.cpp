#include "config.h"
#include "keepalive.h"
#include "http_cache.h"
#include "requests.h"
#include <WebCore/ContentSecurityPolicy.h>
#include <WebCore/Document.h>
#include <WebCore/LocalFrame.h>
#include <WebCore/LocalFrameInlines.h>
#include <WebCore/ResourceHandle.h>
#include <WebCore/ResourceLoader.h>
#include <WebCore/ResourceResponse.h>
#include <WebCore/SubresourceLoader.h>
#include <WebCore/Timer.h>
#include <wtf/NeverDestroyed.h>
#include <algorithm>

namespace SOS2 {
using namespace WebCore;

namespace {
struct KeepaliveLoad {
    WeakPtr<ResourceLoader> loader;
    OrphanRedirects redirects;
};

Vector<KeepaliveLoad> keepaliveLoaders;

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

bool isSimpleOrphanRequest(const ResourceRequest &request,
                           OptionSet<HTTPHeadersToKeepFromCleaning> headersToKeep) {
    ResourceRequest cleaned = request;
    cleanHTTPRequestHeadersForAccessControl(cleaned, headersToKeep);
    return isSimpleCrossOriginAccessRequest(cleaned.httpMethod(), cleaned.httpHeaderFields());
}

// The transports of the cancelled keepalive loads: they send their requests,
// store what their responses set, as any load's, and follow the redirects
// they may (OrphanRedirects); the bodies are dropped. They do not count
// among the six active loads: the page that comes next loads beside them.
class Orphans {
public:
    void add(std::unique_ptr<HTTP::Fetch> &&transport, MonotonicTime started,
             const ResourceRequest &request, bool crossSiteRedirect,
             const OrphanRedirects &redirects, unsigned followed) {
        if (transports.size() >= 32) return;
        transports.push_back({WTF::move(transport), started, request, crossSiteRedirect,
                              redirects, followed});
        if (!timer.isActive()) timer.startRepeating(50_ms);
    }

private:
    struct Orphan {
        std::unique_ptr<HTTP::Fetch> transport;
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
        auto response = makeResponse(orphan.request, orphan.transport->response(),
                                     orphan.crossSiteRedirect);
        clearSiteData(orphan.request, response);
        if (!isRedirect(response)) return false;
        if (!orphan.redirects.follow || orphan.followed >= maximumRedirects) return false;
        auto next = redirectRequest(orphan.request, response, orphan.crossSiteRedirect);
        if (!next || !mayFollow(orphan.redirects, orphan.request, response, *next)) return false;
        auto native = nativeRequest(*next, orphan.crossSiteRedirect);
        if (!native) return false;
        orphan.transport = std::make_unique<HTTP::Fetch>(WTF::move(*native));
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
}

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

const OrphanRedirects *keptAlive(ResourceHandle &handle) {
    for (auto &load : keepaliveLoaders) {
        RefPtr loader = load.loader.get();
        if (loader && loader->handle() == &handle) return &load.redirects;
    }
    return nullptr;
}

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

void addOrphan(std::unique_ptr<HTTP::Fetch> &&transport, MonotonicTime started,
               const ResourceRequest &request, bool crossSiteRedirect,
               const OrphanRedirects &redirects, unsigned followed) {
    static NeverDestroyed<Orphans> orphans;
    orphans->add(WTF::move(transport), started, request, crossSiteRedirect, redirects, followed);
}

void sendOrphaned(const ResourceRequest &request, bool crossSiteRedirect,
                  const OrphanRedirects &redirects, unsigned followed) {
    auto native = nativeRequest(request, crossSiteRedirect);
    if (!native) return;
    addOrphan(std::make_unique<HTTP::Fetch>(WTF::move(*native)), MonotonicTime::now(), request,
              crossSiteRedirect, redirects, followed);
}
}
