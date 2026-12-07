#include "config.h"
#include "web_content.h"
#include "web_browser.h"
#include "web_bar.h"
#include <WebCore/Document.h>
#include <WebCore/DocumentView.h>
#include <WebCore/DocumentLoader.h>
#include <WebCore/DocumentPage.h>
#include <WebCore/DocumentWriter.h>
#include <WebCore/EmptyFrameLoaderClient.h>
#include <WebCore/FrameLoader.h>
#include <WebCore/FrameLoadRequest.h>
#include <WebCore/FrameLoaderTypes.h>
#include <WebCore/FrameTree.h>
#include <WebCore/FrameTreeSyncData.h>
#include <WebCore/HTMLFrameOwnerElement.h>
#include <WebCore/LocalFrame.h>
#include <WebCore/LocalFrameInlines.h>
#include <WebCore/LocalFrameView.h>
#include <WebCore/MIMETypeRegistry.h>
#include <WebCore/Page.h>
#include <WebCore/PageConfiguration.h>
#include <WebCore/SharedBuffer.h>
#include <WebCore/SubstituteData.h>
#include <wtf/RunLoop.h>
#include <cstring>
// Last: the native ABI header defines generic macros (USER_FILE_READ, SYS_*).
#include <sos2.h>

namespace SOS2 {
using namespace WebCore;

// YouTube's sites, its embeds and the servers its player streams from.
static bool youTube(const URL &url) {
    auto host = url.host();
    for (auto domain :
         {"youtube.com"_s, "youtu.be"_s, "youtube-nocookie.com"_s, "googlevideo.com"_s}) {
        if (host == domain || (host.length() > domain.length() && host.endsWith(domain) &&
                               host[host.length() - domain.length() - 1] == '.'))
            return true;
    }
    return false;
}

static String browserUserAgent(const URL &url) {
    // YouTube's pages and video servers see an Android WebView. Its stream
    // protection sends a player it has not attested about a minute of video and
    // then no more. It never attests this engine as Safari on an iPhone, as
    // Chrome on Android or as WebKit's own mobile browser; as Safari on a Mac
    // it does, but sends its desktop site. A WebView needs no attestation and
    // keeps the mobile site. Elsewhere a Chrome identity fails other checks:
    // Google answers every search with its robot check.
    if (youTube(url))
        return "Mozilla/5.0 (Linux; Android 10; K; wv) AppleWebKit/537.36 (KHTML, like Gecko) Version/4.0 Chrome/144.0.0.0 Mobile Safari/537.36 SOS2/1.0"_s;
    // A mobile browser on every device, the tablet and PCs included: sites send
    // their mobile pages, which the devices' cores load in half the time
    // (YouTube's showed content after 6-7.5 s on the Nexus 5, its desktop one
    // after 12-14 s, in 154 MiB rather than 396). Safari on the iPhone, whose
    // engine this is, keeps sites' WebKit paths; Safari's tokens as they stand,
    // Version/ above all: without it, or advertising ARM with Safari, Google
    // selects its obsolete WAP tier and rejects searches before scripts can
    // run. SOS2/ keeps our own identity.
    return "Mozilla/5.0 (iPhone; CPU iPhone OS 18_0 like Mac OS X) AppleWebKit/605.1.15 (KHTML, like Gecko) Version/18.0 Mobile/15E148 Safari/604.1 SOS2/1.0"_s;
}

class NativeFrameLoaderClient final : public EmptyFrameLoaderClient {
    WTF_DEPRECATED_MAKE_FAST_ALLOCATED(NativeFrameLoaderClient);
    LocalFrame &frame;

public:
    NativeFrameLoaderClient(LocalFrame &frame, FrameLoader &loader)
        : EmptyFrameLoaderClient(loader), frame(frame) { }

    bool hasWebView() const final { return true; }

    bool canHandleRequest(const ResourceRequest &request) const final {
        // blob: documents are loaded by BlobRegistryImpl's ResourceHandle,
        // about:srcdoc is an iframe's srcdoc.
        auto &url = request.url();
        return url.protocolIsInHTTPFamily() || url.protocolIsData() || url.protocolIsBlob() ||
               url.isAboutBlank() || url.isAboutSrcDoc();
    }

    // An <iframe>'s or <frame>'s frame, with a client of its own, as WebKit's
    // web process makes one (WebFrame::createSubframe): every frame of the
    // page in this process, whatever its origin.
    RefPtr<LocalFrame> createFrame(const AtomString &name, HTMLFrameOwnerElement &owner) final {
        RefPtr page = frame.page();
        if (!page) return nullptr;
        auto sandboxFlags = owner.sandboxFlags();
        sandboxFlags.add(frame.effectiveSandboxFlags());
        auto referrerPolicy = owner.referrerPolicy();
        if (RefPtr top = page->localTopDocument();
            referrerPolicy == ReferrerPolicy::EmptyString && top)
            referrerPolicy = top->referrerPolicy();
        Ref subframe = LocalFrame::createSubframe(
            *page,
            [](LocalFrame &frame, FrameLoader &loader) -> UniqueRef<LocalFrameLoaderClient> {
                return makeUniqueRefWithoutRefCountedCheck<NativeFrameLoaderClient>(frame, loader);
            },
            generateFrameIdentifier(), sandboxFlags, referrerPolicy, owner,
            FrameTreeSyncData::create());
        subframe->tree().setSpecifiedName(name);
        subframe->init();
        // Script that ran meanwhile may have removed it.
        if (!subframe->page()) return nullptr;
        return subframe;
    }

    bool canShowMIMEType(const String &type) const final {
        return MIMETypeRegistry::isSupportedNonImageMIMEType(type) ||
               MIMETypeRegistry::isSupportedImageMIMEType(type);
    }

    bool canShowMIMETypeAsHTML(const String &type) const final { return type == "text/html"_s; }

    String userAgent(const URL &url) const final { return browserUserAgent(url); }

    void dispatchDecidePolicyForNavigationAction(
        const NavigationAction &, const ResourceRequest &request, const ResourceResponse &,
        FormState *, const String &, std::optional<NavigationIdentifier>,
        std::optional<HitTestResult> &&, bool, NavigationUpgradeToHTTPSBehavior, SandboxFlags,
        PolicyDecisionMode, FramePolicyFunction &&callback) final {
        callback(canHandleRequest(request) ? PolicyAction::Use : PolicyAction::Ignore);
    }

    void dispatchDecidePolicyForNewWindowAction(const NavigationAction &, const ResourceRequest &,
                                                FormState *, const String &,
                                                std::optional<HitTestResult> &&,
                                                FramePolicyFunction &&callback) final {
        callback(PolicyAction::Ignore);
    }

    void dispatchDecidePolicyForResponse(const ResourceResponse &response, const ResourceRequest &,
                                         const String &, FramePolicyFunction &&callback) final {
        callback(canShowMIMEType(response.mimeType()) ? PolicyAction::Use : PolicyAction::Ignore);
    }

    void transitionToCommittedForNewPage(InitializingIframe) final {
        auto size = frame.view() ? frame.view()->size()
                                 : IntSize(int(viewWidth()), int(USER_SURFACE_HEIGHT));
        frame.createView(size, std::nullopt, IntSize());
    }

    void committedLoad(DocumentLoader *loader, const SharedBuffer &data) final {
        loader->commitData(data);
    }

    // DocumentLoader ends its writer after this callback.
    void finishedLoading(DocumentLoader *) final { }

    void dispatchDidFinishLoad() final {
        if (frame.isMainFrame()) browserCommitted(*frame.document());
    }

    void loadError(const ResourceError &error) {
        // WebCore cancels a blocked address's load (FrameLoader::blockedError);
        // that one still fails.
        if (error.isCancellation() && !SOS2::isBlockedError(error)) return;
        // An iframe that fails stays empty; the page's own frame shows why.
        if (!frame.isMainFrame()) return;
        browserFailed(error.failingURL());
        RunLoop::mainSingleton().dispatch([frame = Ref{frame},
                                           document = RefPtr{frame.document()}] {
            // A newer navigation owns the frame. Never replace it with an old error.
            if (frame->loader().provisionalDocumentLoader() || frame->document() != document.get())
                return;
            const char *html =
                "<!doctype html><title>Website unavailable</title><body style='font:20px sans-serif;margin:24px'><h1>Website unavailable</h1><p>The connection failed or the website's certificate could not be verified.</p><p>Check the address, network connection and system clock, then try again.</p>";
            auto content = SharedBuffer::create(
                std::span<const uint8_t>(reinterpret_cast<const uint8_t *>(html), strlen(html)));
            URL blank("about:blank"_s);
            ResourceResponse response(URL(blank), "text/html"_s, content->size(), "UTF-8"_s);
            SubstituteData substitute(WTF::move(content), URL(), WTF::move(response),
                                      SubstituteData::SessionHistoryVisibility::Hidden);
            frame->loader().load(FrameLoadRequest(frame.get(), ResourceRequest(WTF::move(blank)),
                                                  WTF::move(substitute)));
        });
    }

    void dispatchDidFailProvisionalLoad(const ResourceError &error, WillContinueLoading,
                                        WillInternallyHandleFailure) final {
        loadError(error);
    }

    void dispatchDidFailLoad(const ResourceError &error) final { loadError(error); }
};

// A shared worker's page (web_workers.cpp), which shows nothing and loads
// what its worker asks for as the browser's page would, with its identity;
// its cookies' same-site checks are the worker's, as in WebKit's worker
// processes.
class WorkerFrameLoaderClient final : public EmptyFrameLoaderClient {
    WTF_DEPRECATED_MAKE_FAST_ALLOCATED(WorkerFrameLoaderClient);

public:
    explicit WorkerFrameLoaderClient(FrameLoader &loader) : EmptyFrameLoaderClient(loader) { }

    String userAgent(const URL &url) const final { return browserUserAgent(url); }

    bool isRemoteWorkerFrameLoaderClient() const final { return true; }
};

void configureWorkerNavigation(PageConfiguration &configuration) {
    auto &parameters = std::get<PageConfiguration::LocalMainFrameCreationParameters>(
        configuration.mainFrameCreationParameters);
    parameters.clientCreator = [](LocalFrame &,
                                  FrameLoader &loader) -> UniqueRef<LocalFrameLoaderClient> {
        return makeUniqueRefWithoutRefCountedCheck<WorkerFrameLoaderClient>(loader);
    };
    parameters.effectiveSandboxFlags = {};
}

void configureNavigation(PageConfiguration &configuration) {
    std::get<PageConfiguration::LocalMainFrameCreationParameters>(
        configuration.mainFrameCreationParameters)
        .clientCreator = [](LocalFrame &frame,
                            FrameLoader &loader) -> UniqueRef<LocalFrameLoaderClient> {
        return makeUniqueRefWithoutRefCountedCheck<NativeFrameLoaderClient>(frame, loader);
    };
}
}
