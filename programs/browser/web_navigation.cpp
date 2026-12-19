#include "config.h"
#include "web_content.h"
#include "web_browser.h"
#include "web_bar.h"
#include "web_downloads.h"
#include <WebCore/BackForwardCache.h>
#include <WebCore/BackForwardClient.h>
#include <WebCore/Chrome.h>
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
#include <WebCore/HistoryController.h>
#include <WebCore/HistoryItem.h>
#include <WebCore/LocalFrame.h>
#include <WebCore/LocalFrameInlines.h>
#include <WebCore/LocalFrameView.h>
#include <WebCore/MIMETypeRegistry.h>
#include <WebCore/NavigationAction.h>
#include <WebCore/Page.h>
#include <WebCore/PageConfiguration.h>
#include <WebCore/Settings.h>
#include <WebCore/SharedBuffer.h>
#include <WebCore/SubstituteData.h>
#include <WebCore/WindowFeatures.h>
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

    // A page Back or Forward can show again as it was (the back-forward
    // cache, web_main.cpp), as WebCore's rules allow.
    bool canCachePage() const final { return true; }

    // A load's session history entry (SessionHistory below), made from the
    // main frame, as WebKit's UI process completes a frame's item into one:
    // Back from an iframe's entry goes back in that frame alone.
    RefPtr<HistoryItem> createHistoryItemTree(bool clipAtTarget,
                                              BackForwardItemIdentifier item) const final {
        return frame.rootFrame().loader().history().createItemTree(frame, clipAtTarget, item);
    }

    // Back, Forward, history.go() and the Navigation API's traversals go to
    // the session history's entry, as WebKit's UI process lets them go to
    // one of its list: the empty client's answer stopped every one.
    ShouldGoToHistoryItem shouldGoToHistoryItem(HistoryItem &, IsSameDocumentNavigation) const final {
        return ShouldGoToHistoryItem::Yes;
    }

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

    // What a frame shows rather than saves, as WebKit's web process
    // answers: media, scripts, JSON and text of any kind among them.
    bool canShowMIMEType(const String &type) const final {
        return MIMETypeRegistry::canShowMIMEType(type);
    }

    bool canShowMIMETypeAsHTML(const String &type) const final { return type == "text/html"_s; }

    // What an <object> or <embed> shows, as WebKit's web process answers:
    // an image, or a frame for any other type a frame shows (or for an
    // address with no type to go by). SOS2 has no plug-ins.
    ObjectContentType objectContentType(const URL &url, const String &mimeType) final {
        String type = mimeType;
        if (type.isEmpty()) {
            auto path = url.path();
            auto dot = path.reverseFind('.');
            if (dot == notFound) return ObjectContentType::Frame;
            type = MIMETypeRegistry::mimeTypeForExtension(path.substring(dot + 1));
            if (type.isEmpty()) return ObjectContentType::Frame;
        }
        if (MIMETypeRegistry::isSupportedImageMIMEType(type)) return ObjectContentType::Image;
        if (MIMETypeRegistry::isSupportedNonImageMIMEType(type)) return ObjectContentType::Frame;
        return ObjectContentType::None;
    }

    String userAgent(const URL &url) const final { return browserUserAgent(url); }

    // A link with a download attribute saves its target (startDownload); a
    // frame's sandbox may forbid it (PolicyChecker).
    void dispatchDecidePolicyForNavigationAction(
        const NavigationAction &action, const ResourceRequest &request, const ResourceResponse &,
        FormState *, const String &, std::optional<NavigationIdentifier>,
        std::optional<HitTestResult> &&, bool, NavigationUpgradeToHTTPSBehavior, SandboxFlags,
        PolicyDecisionMode, FramePolicyFunction &&callback) final {
        if (!canHandleRequest(request)) callback(PolicyAction::Ignore);
        else if (!action.downloadAttribute().isNull()) callback(PolicyAction::Download);
        else callback(PolicyAction::Use);
    }

    // A link or form to a new window. One that keeps its opener (rel=opener,
    // or a named target) is a popup over this window (dispatchCreatePage),
    // and so is every one in the test runner (web_main.cpp). Without one: a
    // new page of the desktop's for an address it can open (a GET of http or
    // https), else the page's own frame, as a browser without windows would
    // (a form's data, a blob's address). One a script followed without a tap
    // opens nothing, as blocked popups don't, unless the setting lets scripts
    // open windows (the test runner's).
    void dispatchDecidePolicyForNewWindowAction(const NavigationAction &action,
                                                const ResourceRequest &request, FormState *,
                                                const String &, std::optional<HitTestResult> &&,
                                                FramePolicyFunction &&callback) final {
        RefPtr doc = frame.document();
        bool allowed = action.processingUserGesture() ||
                       frame.settings().javaScriptCanOpenWindowsAutomatically();
        if (allowed && canHandleRequest(request) && doc && !doc->isSandboxed(SandboxFlag::Popups) &&
            (action.newFrameOpenerPolicy() == NewFrameOpenerPolicy::Allow || isTestRunner()))
            return callback(PolicyAction::Use);
        callback(PolicyAction::Ignore);
        if (!allowed || !canHandleRequest(request)) return;
        if (!doc || doc->isSandboxed(SandboxFlag::Popups)) return;
        if (request.httpMethod() == "GET"_s &&
            !doc->isSandboxed(SandboxFlag::PropagatesToAuxiliaryBrowsingContexts) &&
            browserOpen(request.url()))
            return;
        if (request.url().protocolIsData()) return;
        if (!frame.isMainFrame() && doc->isSandboxed(SandboxFlag::TopNavigation) &&
            doc->isSandboxed(SandboxFlag::TopNavigationByUserActivation))
            return;
        RefPtr main = dynamicDowncast<LocalFrame>(frame.mainFrame());
        if (!main) return;
        RunLoop::mainSingleton().dispatch(
            [main = main.releaseNonNull(), doc = doc.releaseNonNull(),
             fromMain = frame.isMainFrame(), request = ResourceRequest(request)]() mutable {
                main->loader().load(FrameLoadRequest(
                    WTF::move(doc), doc->securityOrigin(), WTF::move(request), emptyAtom(),
                    fromMain ? InitiatedByMainFrame::Yes : InitiatedByMainFrame::Unknown));
            });
    }

    // The popup a link or form opens (above): the card's window that the
    // page's createWindow opens (web_main.cpp). FrameLoader names it and
    // loads the request in it, a form's data included.
    LocalFrame *dispatchCreatePage(const NavigationAction &action, NewFrameOpenerPolicy policy,
                                   const String &name) final {
        RefPtr page = frame.page();
        if (!page) return nullptr;
        WindowFeatures features;
        features.noopener = policy != NewFrameOpenerPolicy::Allow;
        RefPtr popup = page->chrome().createWindow(frame, name, features, action);
        return popup ? popup->localMainFrame() : nullptr;
    }

    // An attachment, or a type no frame shows, is saved
    // (convertMainResourceLoadToDownload). A 204 or 205 leaves the frame as
    // it was, as HTML's navigation does, and so does an error the frame
    // cannot show: that is no file.
    void dispatchDecidePolicyForResponse(const ResourceResponse &response, const ResourceRequest &,
                                         const String &, FramePolicyFunction &&callback) final {
        int status = response.httpStatusCode();
        bool shown = canShowMIMEType(response.mimeType());
        if (status == 204 || status == 205) callback(PolicyAction::Ignore);
        else if (status < 400 && (response.isAttachment() || !shown))
            callback(PolicyAction::Download);
        else callback(shown ? PolicyAction::Use : PolicyAction::Ignore);
    }

    // A frame's download (web_downloads.h): a link's download attribute, or
    // a data: address the response policy saves.
    void startDownload(const ResourceRequest &request, const String &suggestedName,
                       FromDownloadAttribute) final {
        SOS2::startDownload(request, suggestedName);
    }

    // A response the policy above saves: its load goes on into the file.
    void convertMainResourceLoadToDownload(DocumentLoader *loader, const ResourceRequest &request,
                                           const ResourceResponse &response) final {
        if (loader) SOS2::convertToDownload(*loader, request, response);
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
        if (frame.isMainFrame()) browserCommitted(frame);
    }

    void loadError(const ResourceError &error) {
        // WebCore cancels a blocked address's load (FrameLoader::blockedError);
        // that one still fails.
        if (error.isCancellation() && !SOS2::isBlockedError(error)) return;
        // An iframe that fails stays empty; the page's own frame shows why.
        if (!frame.isMainFrame()) return;
        browserFailed(frame, error.failingURL());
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

// The page's session history: the entries WebCore adds, each its main frame's
// history item with its frames' items below it, as WebKit's UI process keeps
// them, but here the very items the frames use (one process: no copies to
// keep in step). Entries past the current one go when a new one comes, and the
// oldest beyond 50, as in Chrome and Firefox (WebKit keeps 100), with what the
// back-forward cache keeps for them.
class SessionHistory final : public BackForwardClient {
    Vector<Ref<HistoryItem>> entries;
    size_t current = 0; // 0 while entries is empty

    static HistoryItem *find(HistoryItem &item, FrameIdentifier frame) {
        if (item.frameID() == frame) return &item;
        for (auto &child : item.children())
            if (auto *found = find(child.get(), frame)) return found;
        return nullptr;
    }

    void addItem(Ref<HistoryItem> &&item) final {
        auto drop = [&](size_t from, size_t count) {
            for (size_t i = from; i < from + count; ++i)
                BackForwardCache::singleton().remove(entries[i]);
            entries.removeAt(from, count);
        };
        if (!entries.isEmpty()) drop(current + 1, entries.size() - current - 1);
        entries.append(WTF::move(item));
        if (entries.size() > 50) drop(0, 1);
        current = entries.size() - 1;
    }

public:
    // WebCore has already put the frame's new item under its parent's.
    void setChildItem(BackForwardFrameItemIdentifier, Ref<HistoryItem> &&) final { }

    void goToItem(HistoryItem &item) final {
        auto index = entries.findIf([&](auto &entry) { return entry.get() == item; });
        if (index != notFound) current = index;
    }

    Vector<Ref<HistoryItem>> allItems(FrameIdentifier frame) final {
        Vector<Ref<HistoryItem>> items;
        for (auto &entry : entries)
            if (auto *item = find(entry.get(), frame)) items.append(*item);
        return items;
    }

    RefPtr<HistoryItem> itemAtIndex(int distance, FrameIdentifier frame) final {
        auto index = static_cast<long>(current) + distance;
        if (index < 0 || index >= static_cast<long>(entries.size())) return nullptr;
        auto &entry = entries[index].get();
        if (auto *item = find(entry, frame)) return item;
        return &entry;
    }

    unsigned backListCount() const final { return current; }

    unsigned forwardListCount() const final {
        return entries.isEmpty() ? 0 : entries.size() - current - 1;
    }

    bool containsItem(const HistoryItem &item) const final {
        return entries.containsIf([&](auto &entry) { return entry.get() == item; });
    }

    void close() final {
        entries.clear();
        current = 0;
    }
};

void configureNavigation(PageConfiguration &configuration) {
    configuration.backForwardClient = adoptRef(*new SessionHistory);
    std::get<PageConfiguration::LocalMainFrameCreationParameters>(
        configuration.mainFrameCreationParameters)
        .clientCreator = [](LocalFrame &frame,
                            FrameLoader &loader) -> UniqueRef<LocalFrameLoaderClient> {
        return makeUniqueRefWithoutRefCountedCheck<NativeFrameLoaderClient>(frame, loader);
    };
}
}
