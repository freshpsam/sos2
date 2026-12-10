#pragma once
#include "http_client.h"
#include <WebCore/StoredCredentialsPolicy.h>
#include <wtf/CompletionHandler.h>
#include <memory>
#include <vector>

namespace WTF {
class URL;
}

namespace WebCore {
class HTTPHeaderMap;
struct PageConfiguration;
class ResourceHandle;
class ResourceLoader;
class ResourceRequest;
class SecurityOrigin;
class SubresourceLoader;
struct ResourceLoaderOptions;
}

// What other parts of the browser ask of its network loads
// (web_network.cpp).
namespace SOS2 {
// Fetch's limit on a load's redirects, which WebCore keeps for the loads it
// drives (SubresourceLoader): synchronous loads and downloads follow theirs
// without it.
constexpr unsigned maximumRedirects = 20;

// Whether the network takes an http or https address: not one of the
// system's own hosts (.sos2.local), at most 8192 characters, and on a port and
// IP address fetch allows.
bool addressAllowed(const WTF::URL &);

// A page's network loads, WebSockets and storage (web_main.cpp, workers).
void configureNetwork(WebCore::PageConfiguration &);

// The rest of a frame's load, which a download takes over
// (web_downloads.cpp). False for a handle the network does not load; else its
// transport, or none when the whole body is in held, and the body bytes the
// load had not passed on (held). The load stops.
bool takeNetworkLoad(WebCore::ResourceHandle &, std::unique_ptr<HTTP::Fetch> &transport,
                     std::vector<uint8_t> &held);

// A beacon's or ping's CORS preflight, which asks for the given headers and
// completes with whether the request may go.
void preflight(const WebCore::ResourceRequest &, const WebCore::HTTPHeaderMap &headers,
               WebCore::SecurityOrigin &origin, WebCore::SecurityOrigin &topOrigin,
               WebCore::StoredCredentialsPolicy, WTF::CompletionHandler<void(bool)> &&);

// A fetch with the keepalive flag, which the loader strategy starts: its
// request still goes out if it is cancelled before its response comes (its
// page or worker gone), even before the strategy starts it (sendIfKeptAlive,
// when the strategy removes it unstarted; sendKeptAlive, when its page went
// during its CORS preflight), and follows the redirects WebCore's loader
// would follow.
void trackKeepalive(WebCore::SubresourceLoader &);
void sendIfKeptAlive(WebCore::ResourceLoader &);
void sendKeptAlive(const WebCore::ResourceRequest &, const WebCore::ResourceLoaderOptions &,
                   WebCore::SecurityOrigin &);
}
