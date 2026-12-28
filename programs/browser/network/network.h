#pragma once
#include "http/client.h"
#include <WebCore/StoredCredentialsPolicy.h>
#include <wtf/CompletionHandler.h>
#include <memory>
#include <vector>

namespace WebCore {
class HTTPHeaderMap;
struct PageConfiguration;
class ResourceHandle;
class ResourceRequest;
class SecurityOrigin;
}

// What other parts of the browser ask of its network loads (network.cpp).
namespace SOS2 {
// A page's network loads, WebSockets and storage (window.cpp, workers).
void configureNetwork(WebCore::PageConfiguration &);

// The rest of a frame's load, which a download takes over
// (downloads.cpp). False for a handle the network does not load; else its
// transport, or none when the whole body is in held, and the body bytes the
// load had not passed on (held). The load stops.
bool takeNetworkLoad(WebCore::ResourceHandle &, std::unique_ptr<HTTP::Fetch> &transport,
                     std::vector<uint8_t> &held);

// A beacon's or ping's CORS preflight, which asks for the given headers and
// completes with whether the request may go.
void preflight(const WebCore::ResourceRequest &, const WebCore::HTTPHeaderMap &headers,
               WebCore::SecurityOrigin &origin, WebCore::SecurityOrigin &topOrigin,
               WebCore::StoredCredentialsPolicy, WTF::CompletionHandler<void(bool)> &&);
}
