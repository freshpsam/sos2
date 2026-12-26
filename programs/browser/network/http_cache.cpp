#include "config.h"
#include "http_cache.h"
#include "requests.h"
#include "browser/storage/storage.h"
#include <WebCore/BackForwardCache.h>
#include <WebCore/CacheValidation.h>
#include <WebCore/ClientOrigin.h>
#include <WebCore/HTTPHeaderNames.h>
#include <WebCore/HTTPStatusCodes.h>
#include <WebCore/MemoryCache.h>
#include <WebCore/SecurityOrigin.h>
#include <algorithm>
#include <cmath>
#include <list>

namespace SOS2 {
using namespace WebCore;

namespace {
std::list<CacheEntry> cache; // the least recently used first; a hit moves no other
size_t cacheBytes = 0;
constexpr size_t cacheLimit = 4 * 1024 * 1024, cacheEntries = 256;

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

// How the keys of everything kept from an address begin.
std::string keyStart(const URL &url) {
    return utf8(url.viewWithoutFragmentIdentifier().toString()) + '\n';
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
}

std::string keyFor(const ResourceRequest &request) {
    return keyStart(request.url()) + utf8(partitionOriginFor(request).toString()) + '\n' +
           (request.allowCookies() ? '1' : '0');
}

CacheEntry *findCached(const std::string &key, const HTTP::Headers &headers) {
    auto wall = WallTime::now();
    auto monotonic = MonotonicTime::now();
    forgetCached([&](auto &entry) {
        return std::abs(((wall - entry.wall) - (monotonic - entry.monotonic)).value()) > 2;
    });
    auto at = std::find_if(cache.begin(), cache.end(), [&](auto &entry) {
        return entry.key == key &&
               std::all_of(entry.varying.begin(), entry.varying.end(), [&](auto &header) {
                   return HTTP::combinedHeader(headers, header.first) == header.second;
               });
    });
    if (at == cache.end()) return nullptr;
    cache.splice(cache.end(), cache, at);
    return &cache.back();
}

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

std::optional<HTTP::Headers> varyingHeaders(const ResourceResponse &response,
                                            const HTTP::Headers &headers) {
    HTTP::Headers values;
    auto vary = headerBytes(response.httpHeaderField(HTTPHeaderName::Vary));
    for (auto name : HTTP::items(vary)) {
        if (name.empty()) continue;
        auto lower = HTTP::lower(name);
        if (lower == "*") return std::nullopt;
        values.emplace_back(lower, HTTP::combinedHeader(headers, lower));
    }
    return values;
}

std::optional<CacheEntry> entryFor(const std::string &key, const ResourceRequest &request,
                                   const ResourceResponse &response, const HTTP::Headers &sent) {
    auto varying = storable(request, response) ? varyingHeaders(response, sent) : std::nullopt;
    if (!varying) return std::nullopt;
    return CacheEntry{key, partitionOriginFor(request), response, nullptr, WTF::move(*varying)};
}

void storeCached(CacheEntry &&entry) {
    forgetKey(entry.key);
    cacheBytes += bodySize(entry);
    cache.push_back(WTF::move(entry));
    while (cacheBytes > cacheLimit || cache.size() > cacheEntries) {
        cacheBytes -= bodySize(cache.front());
        cache.pop_front();
    }
}

void forgetKey(const std::string &key) {
    forgetCached([&](auto &entry) { return entry.key == key; });
}

void forgetAddress(const URL &url) {
    forgetCached([start = keyStart(url)](auto &entry) { return entry.key.starts_with(start); });
}

OptionSet<ClearSiteDataValue> clearSiteData(const ResourceRequest &request,
                                            const ResourceResponse &response) {
    auto values = parseClearSiteDataHeader(response); // none unless trustworthy
    if (!values.containsAny(
            {ClearSiteDataValue::Cache, ClearSiteDataValue::Cookies, ClearSiteDataValue::Storage}))
        return {};
    auto client = SecurityOriginData::fromURL(response.url());
    ClientOrigin origin{partitionOriginFor(request), client};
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
    if (values.contains(ClearSiteDataValue::Cookies)) clearCookies(response.url());
    if (values.contains(ClearSiteDataValue::Storage)) clearStorage(origin);
    return values;
}
}
