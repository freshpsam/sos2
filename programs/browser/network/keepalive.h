#pragma once
#include "http/client.h"
#include <WebCore/CrossOriginAccessControl.h>
#include <WebCore/FetchOptions.h>
#include <WebCore/ResourceRequest.h>
#include <WebCore/SecurityOrigin.h>
#include <WebCore/StoredCredentialsPolicy.h>
#include <wtf/MonotonicTime.h>
#include <wtf/OptionSet.h>
#include <memory>

namespace WebCore {
class ContentSecurityPolicy;
class Document;
class ResourceHandle;
class ResourceLoader;
class ResourceResponse;
class SubresourceLoader;
struct ResourceLoaderOptions;
}

// Keepalive fetches (fetch's keepalive flag), whose requests outlive their
// page or worker: WebKit's network process keeps such a load that is
// cancelled before its response comes (NetworkResourceLoader::abort), its
// page or worker gone or a script's abort, and so do these.
namespace SOS2 {
// A fetch with the keepalive flag, which the loader strategy starts: its
// request still goes out if it is cancelled before its response comes (its
// page or worker gone), even before the strategy starts it (sendIfKeptAlive,
// when the strategy removes it unstarted; sendKeptAlive, when its page went
// during its CORS preflight), and follows the redirects WebCore's loader
// would follow.
void trackKeepalive(WebCore::SubresourceLoader &);
void sendIfKeptAlive(WebCore::ResourceLoader &);
std::shared_ptr<WebCore::ContentSecurityPolicy> snapshotCSP(WebCore::Document *);
void sendKeptAlive(const WebCore::ResourceRequest &, const WebCore::ResourceLoaderOptions &,
                   WebCore::SecurityOrigin &,
                   std::shared_ptr<WebCore::ContentSecurityPolicy> = nullptr);

// The redirects that the request of such a load follows once cancelled,
// without WebCore: in fetch's "follow" mode, those WebCore's loader would
// follow (SubresourceLoader's checkRedirectionCrossOriginAccessControl), as
// WebKit's network process checks them for such loads. In no-cors mode any;
// in same-origin mode those within its origin; in CORS mode a cross-origin
// request's redirect passes the CORS check, and its origin turns opaque on
// the way to yet another origin.
struct OrphanRedirects {
    bool follow = false;
    WebCore::FetchOptions::Mode mode = WebCore::FetchOptions::Mode::NoCors;
    RefPtr<WebCore::SecurityOrigin> origin; // the request's, null if unknown
    WebCore::StoredCredentialsPolicy credentials = WebCore::StoredCredentialsPolicy::DoNotUse;
    bool secure = false; // a secure context's request
    OptionSet<WebCore::HTTPHeadersToKeepFromCleaning> headersToKeep = {};
    std::shared_ptr<WebCore::ContentSecurityPolicy> csp;
    URL initialURL;
};

// How the keepalive load that a handle carries goes on, if it carries one.
const OrphanRedirects *keptAlive(WebCore::ResourceHandle &);

// Whether the next request may follow the response (OrphanRedirects), with
// an opaque origin from now on where it turns so. A secure context's goes to
// no address that is not (mixed content). Unless its credentials mode is
// include, cookies go no further once it leaves its origin, as fetch's
// response tainting decides. WebCore's loader does both for a live load.
bool mayFollow(OrphanRedirects &, const WebCore::ResourceRequest &,
               const WebCore::ResourceResponse &, WebCore::ResourceRequest &next);

// Takes a cancelled keepalive load's transport. started: when the transport
// started, which loadTimeout counts from; followed: the redirects that led
// to its request.
void addOrphan(std::unique_ptr<HTTP::Fetch> &&transport, MonotonicTime started,
               const WebCore::ResourceRequest &, bool crossSiteRedirect, const OrphanRedirects &,
               unsigned followed);

// Sends the request of a keepalive load cancelled before it sent it: one
// not yet begun, or the next request of the redirects it followed.
void sendOrphaned(const WebCore::ResourceRequest &, bool crossSiteRedirect,
                  const OrphanRedirects &, unsigned followed = 0);
}
