#pragma once
#include <wtf/Vector.h>

namespace WebCore {
struct FetchOptions;
class FrameLoader;
class HTTPHeaderMap;
class ResourceError;
class ResourceRequest;
class ResourceResponse;
}

namespace SOS2 {
// Synchronous resource load (XMLHttpRequest): checks mixed content, CSP,
// credentials, CORS and preflights across every redirect hop.
void loadResourceSynchronously(WebCore::FrameLoader &, const WebCore::ResourceRequest &,
                               const WebCore::FetchOptions &,
                               const WebCore::HTTPHeaderMap &originalHeaders,
                               WebCore::ResourceError &, WebCore::ResourceResponse &,
                               WTF::Vector<uint8_t> &);
}
