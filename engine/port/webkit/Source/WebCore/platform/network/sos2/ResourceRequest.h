#pragma once
#include <WebCore/ResourceRequestBase.h>

namespace WebCore {
class ResourceRequest : public ResourceRequestBase {
public:
    ResourceRequest()
        : ResourceRequestBase(URL(), ResourceRequestCachePolicy::UseProtocolCachePolicy) { }

    explicit ResourceRequest(String &&url) : ResourceRequest(URL({}, WTF::move(url))) { }

    ResourceRequest(URL &&url)
        : ResourceRequestBase(WTF::move(url), ResourceRequestCachePolicy::UseProtocolCachePolicy) {
    }

    ResourceRequest(
        URL &&url, const String &referrer,
        ResourceRequestCachePolicy policy = ResourceRequestCachePolicy::UseProtocolCachePolicy)
        : ResourceRequestBase(WTF::move(url), policy) {
        setHTTPReferrer(referrer);
    }

    ResourceRequest(ResourceRequestBase &&base) : ResourceRequestBase(WTF::move(base)) { }

private:
    friend class ResourceRequestBase;

    void doUpdatePlatformRequest() { }

    void doUpdateResourceRequest() { }

    void doUpdatePlatformHTTPBody() { }

    void doUpdateResourceHTTPBody() { }
};
}

namespace WTF {
template <> struct MarkableTraits<WebCore::ResourceRequest> {
    static bool isEmptyValue(const WebCore::ResourceRequest &request) { return request.isNull(); }

    static WebCore::ResourceRequest emptyValue() { return {}; }
};
}
