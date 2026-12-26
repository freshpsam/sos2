#include "config.h"
#include "network.h"
#include "http_cache.h"
#include "keepalive.h"
#include "requests.h"
#include "sniffing.h"
#include "browser/workers/service_workers.h"
#include "websocket.h"
#include <WebCore/CacheValidation.h>
#include <WebCore/CrossOriginAccessControl.h>
#include <WebCore/Document.h>
#include <WebCore/HTTPHeaderNames.h>
#include <WebCore/HTTPParsers.h>
#include <WebCore/HTTPStatusCodes.h>
#include <WebCore/NetworkLoadMetrics.h>
#include <WebCore/NetworkingContext.h>
#include <WebCore/PageConfiguration.h>
#include <WebCore/ResourceHandle.h>
#include <WebCore/SecurityOrigin.h>
#include "platform/network/ResourceHandleInternal.h"
#include "platform/WebCorePersistentCoders.h"
#include <WebCore/ResourceHandleClient.h>
#include <WebCore/ResourceError.h>
#include <WebCore/ResourceResponse.h>
#include <WebCore/SharedBuffer.h>
#include <WebCore/SocketProvider.h>
#include <WebCore/ThreadableWebSocketChannel.h>
#include <WebCore/Timer.h>
#include <WebCore/WebSocketChannelClient.h>
#include <WebCore/WebTransportSession.h>
#include <wtf/CompletionHandler.h>
#include <wtf/ListHashSet.h>
#include <wtf/NeverDestroyed.h>
#include <wtf/RunLoop.h>
#include <wtf/persistence/PersistentEncoder.h>
#include <wtf/persistence/PersistentDecoder.h>
#include <memory>
#include <unordered_map>
#include <algorithm>
#include <span>

namespace SOS2 {
using namespace WebCore;

namespace {
class NetworkLoad;
std::unordered_map<ResourceHandle *, std::shared_ptr<NetworkLoad>> loads;
// At most six loads have a transport at a time. A page may start hundreds:
// the others wait here and begin in this order.
constexpr unsigned maximumActiveLoads = 6;
unsigned activeLoads = 0;
ListHashSet<ResourceHandle *> waitingLoads;

void beginWaitingLoads();

// Waiting loads begin on the event loop's next turn, if there is room.
void scheduleWaitingLoads() {
    static NeverDestroyed<Timer> timer{[] { beginWaitingLoads(); }};
    if (!waitingLoads.isEmpty()) timer->startOneShot(0_s);
}

// A load's transport ended, or is no longer the load's.
void releaseActiveLoad() {
    --activeLoads;
    scheduleWaitingLoads();
}

class NetworkLoad : public std::enable_shared_from_this<NetworkLoad> {
public:
    ResourceHandle *handle;
    ResourceRequest request;
    Timer timer;
    bool deferred = false, cancelled = false, waiting = false;
    bool crossSiteRedirect = false;
    // loadTimeout starts with the first transport or cache hit. Waiting in the
    // six-load queue is not charged: loads behind slow ones must still start.
    std::optional<MonotonicTime> started;
    std::unique_ptr<HTTP::Fetch> transport;
    bool receivedResponse = false;
    // The cache's key for this request, none when it passes the cache by,
    // and the headers sent, which a response may vary on.
    std::string cacheKey;
    HTTP::Headers sentHeaders;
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
        : handle(&handle), request(handle.firstRequest()), timer([this] {
              auto self = shared_from_this();
              tick();
              // A transport that ended is the next load's at once.
              beginWaitingLoads();
          }),
          deferred(deferred) { }

    ~NetworkLoad() { releaseTransport(); }

    void releaseTransport() {
        if (transport) {
            transport.reset();
            releaseActiveLoad();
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

    void fail(const String &message) {
        stop();
        if (handle->client())
            handle->client()->didFail(handle, {"SOS2Network"_s, 1, request.url(), message});
    }

    // A keepalive load cancelled before its response came: its request goes
    // out all the same, started now if it was not yet, and so does the next
    // request of a redirect that waits for WebCore's approval, which no page
    // will give, if the orphans would follow it (OrphanRedirects).
    void orphan(const OrphanRedirects &orphanRules) {
        if (cancelled || cached || receivedResponse || sniffing || !refusedRedirect.isNull())
            return;
        if (transport) {
            addOrphan(std::exchange(transport, nullptr), started.value_or(MonotonicTime::now()),
                      request, crossSiteRedirect, orphanRules, redirects);
            releaseActiveLoad();
        } else if (!waiting) sendOrphaned(request, crossSiteRedirect, orphanRules, redirects);
        else if (pendingRedirect && orphanRules.follow && redirects <= maximumRedirects) {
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
        transport = std::make_unique<HTTP::Fetch>(WTF::move(*native));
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
    // addressAllowed() refuses) still goes to WebCore, as a redirect to this
    // same URL: its manual mode makes it an opaque redirect and its error mode
    // an error, as fetch's redirect modes do, and a load that would follow it
    // fails once approved.
    void follow(ResourceResponse &&response) {
        auto next = redirectRequest(request, response, crossSiteRedirect);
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
                    if (serviceWorkerMayTakeRedirect(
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
            fail("Resource load timed out"_s);
            return;
        }
        if (deferred || waiting) return;
        if (!refusedRedirect.isNull()) {
            fail(refusedRedirect);
            return;
        }
        if (!transport && !cached) {
            // What a redirect leads to goes before the loads that never began.
            if (activeLoads >= maximumActiveLoads) {
                timer.stop();
                waitingLoads.prependOrMoveToFirst(handle);
                return;
            }
            if (!begin()) return;
            if (!started) started = MonotonicTime::now();
        }
        if (cached) {
            if (isRedirect(cached->response)) {
                auto response = std::exchange(cached, std::nullopt)->response;
                handle->checkTAO(response);
                follow(WTF::move(response));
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
            fail(String::fromUTF8(transport->error()));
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
                    } else savedBody.append(std::span<const uint8_t>(chunk));
                }
                auto data = SharedBuffer::create(std::span<const uint8_t>(chunk));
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
                } else forgetKey(entry.key);
            }
            return;
        }
        revalidating.reset();
        if (!cacheKey.empty()) {
            // A new response replaces what was kept, kept itself or not.
            forgetKey(cacheKey);
            saving = entryFor(cacheKey, request, response, sentHeaders);
        }
        handle->checkTAO(response);
        if (isRedirect(response)) {
            if (saving) storeCached(*std::exchange(saving, std::nullopt));
            follow(WTF::move(response));
            return;
        }
        if (handle->shouldContentSniff() && needsSniffing(response)) sniffing = WTF::move(response);
        else respond(WTF::move(response));
    }
};

// Deferred loads keep their place. One that the cache answers takes no
// transport: with hundreds of those, the event loop has a turn every 10 ms.
void beginWaitingLoads() {
    auto until = MonotonicTime::now() + 10_ms;
    while (activeLoads < maximumActiveLoads) {
        auto at = std::find_if(waitingLoads.begin(), waitingLoads.end(), [](auto *handle) {
            return !loads.find(handle)->second->deferred;
        });
        if (at == waitingLoads.end()) return;
        if (MonotonicTime::now() >= until) {
            scheduleWaitingLoads();
            return;
        }
        auto load = loads.find(*at)->second;
        waitingLoads.remove(load->handle);
        load->timer.startRepeating(10_ms);
        load->tick();
    }
}

// A handle's load, if any, no longer in the table.
std::shared_ptr<NetworkLoad> removeLoad(ResourceHandle &handle) {
    auto at = loads.find(&handle);
    if (at == loads.end()) return nullptr;
    auto load = at->second;
    loads.erase(at);
    waitingLoads.remove(&handle);
    return load;
}
}

bool takeNetworkLoad(ResourceHandle &handle, std::unique_ptr<HTTP::Fetch> &transport,
                     std::vector<uint8_t> &held) {
    auto load = removeLoad(handle);
    if (!load) return false;
    if (load->cached) {
        if (auto &body = load->cached->body) held.assign(body->span().begin(), body->span().end());
    } else {
        held = std::exchange(load->held, {});
        // The download's from now on.
        if ((transport = std::exchange(load->transport, nullptr))) releaseActiveLoad();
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

namespace WebCore {
using namespace SOS2;

ResourceHandle::~ResourceHandle() { cancel(); }

ResourceHandleInternal::~ResourceHandleInternal() = default;

bool ResourceHandle::start() {
    auto load = std::make_shared<NetworkLoad>(*this, d->m_defersLoading);
    // ResourceHandleInternal takes the address's user name and password out of
    // it and keeps them, decoded.
    if (!d->m_user.isEmpty() || !d->m_password.isEmpty()) {
        URL url = load->request.url();
        url.setUser(makeStringByReplacingAll(d->m_user, '%', "%25"_s));
        url.setPassword(makeStringByReplacingAll(d->m_password, '%', "%25"_s));
        load->request.setURL(WTF::move(url));
    }
    loads.emplace(this, WTF::move(load));
    // The next page does not wait behind all that this one asked for.
    if (d->m_isMainFrameNavigation) waitingLoads.prependOrMoveToFirst(this);
    else waitingLoads.add(this);
    scheduleWaitingLoads();
    return true;
}

void ResourceHandle::cancel() {
    d->m_failureTimer.stop();
    if (auto load = removeLoad(*this)) {
        if (auto *redirects = keptAlive(*this)) load->orphan(*redirects);
        load->stop();
    }
    d->m_client = nullptr;
}

void ResourceHandle::platformSetDefersLoading(bool value) {
    auto at = loads.find(this);
    if (at == loads.end()) return;
    at->second->deferred = value;
    scheduleWaitingLoads();
}

// Addresses that no part of the browser serves (strategies.cpp).
void ResourceHandle::platformLoadResourceSynchronously(NetworkingContext *,
                                                       const ResourceRequest &request,
                                                       StoredCredentialsPolicy, SecurityOrigin *,
                                                       ResourceError &error,
                                                       ResourceResponse &response,
                                                       Vector<uint8_t> &data) {
    error = {"SOS2Network"_s, 1, request.url(), "Unsupported network URL"_s};
    response = {};
    data.clear();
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
