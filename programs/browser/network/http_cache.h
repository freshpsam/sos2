#pragma once
#include "http/client.h"
#include <WebCore/HTTPParsers.h>
#include <WebCore/ResourceRequest.h>
#include <WebCore/ResourceResponse.h>
#include <WebCore/SecurityOriginData.h>
#include <WebCore/SharedBuffer.h>
#include <wtf/MonotonicTime.h>
#include <wtf/OptionSet.h>
#include <wtf/WallTime.h>
#include <optional>

namespace SOS2 {
// The page process's HTTP cache (RFC 9111), kept in memory: up to 4 MiB of
// response bodies, the least recently used dropped first. It decides as
// WebKit's network process does (NetworkCache): what it keeps, when an entry
// answers as it is, when it is revalidated with its validators first, and
// which cache modes (fetch's, as ResourceRequestCachePolicy) pass it by. A
// redirect is kept as its response and followed again from it. WebCore
// still applies CSP, CORS and the like to what the cache answers.
struct CacheEntry {
    std::string key;
    WebCore::SecurityOriginData topOrigin;
    WebCore::ResourceResponse response;
    RefPtr<WebCore::SharedBuffer> body;
    // The request's values of the headers the response varies on (Vary).
    HTTP::Headers varying;
    // When the response came, or was last revalidated, by both clocks. Ages
    // go by the wall clock, which jumps when SOS2 sets it from the network:
    // an entry is dropped then.
    WallTime wall = WallTime::now();
    MonotonicTime monotonic = MonotonicTime::now();
};

constexpr size_t cacheEntryLimit = 1024 * 1024; // an entry's body

// What a response is kept under: its address without fragment, the top-level
// site partition and whether the request sent credentials, as browsers key
// their caches. Not the Origin header: a soft update's script request has
// one that the page's own fetch of the same script did not
// (updateViaCache "all"), and a CORS check reads the response kept either way.
std::string keyFor(const WebCore::ResourceRequest &);

// The entry kept for a request, its use now the most recent.
CacheEntry *findCached(const std::string &key, const HTTP::Headers &);

// Whether an entry answers a request as it is, or must be revalidated first
// (WebKit's responseNeedsRevalidation, without stale-while-revalidate).
bool fresh(const CacheEntry &, const WebCore::ResourceRequest &);

// The request's values of the headers a response varies on, or none when it
// varies on everything (Vary: *), which no later request matches.
std::optional<HTTP::Headers> varyingHeaders(const WebCore::ResourceResponse &,
                                            const HTTP::Headers &);

// What a response is kept as under key, but for its body, if it is kept; sent:
// the request's headers.
std::optional<CacheEntry> entryFor(const std::string &key, const WebCore::ResourceRequest &,
                                   const WebCore::ResourceResponse &, const HTTP::Headers &sent);

void storeCached(CacheEntry &&);
void forgetKey(const std::string &key);

// A method that may change what is at an address makes what is kept of it
// stale, in every partition (RFC 9111 4.4).
void forgetAddress(const URL &);

// Clear-Site-Data (https://w3c.github.io/webappsec-clear-site-data/), which
// WebKit's network process applies before a response goes on: what the
// response's origin keeps in the partition of the page that asked. "cache"
// takes, as WebKit's does, all the partition of a top-level origin, else what
// the origin's responses left in it. WebCore clears its prefetches.
OptionSet<WebCore::ClearSiteDataValue> clearSiteData(const WebCore::ResourceRequest &,
                                                     const WebCore::ResourceResponse &);
}
