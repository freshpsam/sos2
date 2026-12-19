#pragma once
#include <WebCore/ResourceResponseBase.h>

namespace WebCore {
class ResourceResponse : public ResourceResponseBase {
public:
    ResourceResponse() = default;

    ResourceResponse(URL &&url, String &&mimeType, long long expectedLength, String &&encoding)
        : ResourceResponseBase(WTF::move(url), WTF::move(mimeType), expectedLength,
                               WTF::move(encoding)) { }

    ResourceResponse(ResourceResponseBase &&base) : ResourceResponseBase(WTF::move(base)) { }

    // Content-Disposition's filename, which a link's download attribute is
    // checked against (HTMLAnchorElement) and a download is named from.
    String platformSuggestedFilename() const;

private:
    friend class ResourceResponseBase;

    void doUpdateResourceResponse() { }
};
}
