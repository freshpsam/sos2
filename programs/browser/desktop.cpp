#include "config.h"
#include "desktop.h"
#include <WebCore/Document.h>
#include <WebCore/DocumentLoader.h>
#include <WebCore/DocumentPage.h>
#include <WebCore/FrameLoader.h>
#include <WebCore/FrameLoadRequest.h>
#include <WebCore/BackForwardController.h>
#include <WebCore/HistoryController.h>
#include <WebCore/HistoryItem.h>
#include <WebCore/LocalFrame.h>
#include <WebCore/LocalFrameInlines.h>
#include <WebCore/Page.h>
#include <sos2/system.h>
#include <wtf/text/CString.h>
#include <wtf/WeakHashMap.h>
#include <algorithm>
#include <cstring>

namespace SOS2 {
using namespace WTF;
// Each window's (window.h) address that failed, shown in place of its
// error page's until another load commits.
struct Failure {
    String url;
    // Whether the history's current entry is the address itself, not the page
    // it was to follow.
    bool entered = false;
};
static WeakHashMap<WebCore::Page, Failure> failures;
// The address and title last published.
static String shownURL, shownTitle;

static bool valid(const URL &url) {
    return url.isValid() && (url.protocolIsInHTTPFamily() || url.isAboutBlank()) &&
           url.user().isEmpty() && url.password().isEmpty();
}

static Failure failure(WebCore::LocalFrame &frame) {
    auto *page = frame.page();
    return page ? failures.get(*page) : Failure();
}

URL initialBrowserURL(WebCore::Page &page) {
    URL result("about:blank"_s);
    if (const char *initial = reinterpret_cast<const char *>(uintptr_t(sos2_start()->url))) {
        URL candidate(String::fromUTF8(initial));
        if (valid(candidate)) result = WTF::move(candidate);
        else failures.set(page, Failure{String::fromUTF8(initial)});
    }
    return result;
}

void browserFailed(WebCore::LocalFrame &frame, const URL &url, bool committed) {
    auto *page = frame.page();
    if (!page) return;
    // Only a new address has no entry before it commits. Back and Forward make
    // theirs current as they start, and a reload or a replacement keeps to
    // the current one.
    bool entered = committed || frame.loader().loadType() != WebCore::FrameLoadType::Standard;
    failures.set(*page, Failure{url.string(), entered});
}

void browserCommitted(WebCore::LocalFrame &frame) {
    auto *page = frame.page();
    auto *loader = frame.loader().documentLoader();
    if (!page || !loader) return;
    if (auto failed = failure(frame); !failed.url.isEmpty() && loader->url().isAboutBlank()) {
        // An internal failure document must not replace the last requested
        // address. Where Back or Forward failed it stands for their entry,
        // which the frame has yet to take, as a page's commit does.
        auto &history = frame.loader().history();
        if (RefPtr item = failed.entered ? page->backForward().currentItem() : nullptr) {
            if (item != history.currentItem()) history.setCurrentItem(item.releaseNonNull());
            history.setProvisionalItem(nullptr);
        }
        return;
    }
    failures.remove(*page);
}

static bool loading(WebCore::LocalFrame &frame) {
    auto *provisional = frame.loader().provisionalDocumentLoader();
    return provisional && !provisional->url().isAboutBlank();
}

static URL displayedURL(WebCore::LocalFrame &frame) {
    if (loading(frame)) return frame.loader().provisionalDocumentLoader()->url();
    auto failed = failure(frame).url;
    return failed.isEmpty() ? frame.document()->url() : URL(failed);
}

// While an address loads, or after it failed without an entry of its own, Back
// returns to the entry still current, the page it left; else to the one before.
static bool returnsToCurrent(WebCore::LocalFrame &frame) {
    auto failed = failure(frame);
    return loading(frame) || (!failed.url.isEmpty() && !failed.entered);
}

bool browserCanGoBack(WebCore::Page &page) {
    auto frame = page.localMainFrame();
    if (!frame || !frame->document()) return false;
    if (returnsToCurrent(*frame)) return page.backForward().currentItem();
    return page.backForward().canGoBackOrForward(-1);
}

static void load(WebCore::LocalFrame &frame, URL &&target) {
    frame.loader().load(
        WebCore::FrameLoadRequest(frame, WebCore::ResourceRequest(WTF::move(target))));
}

// Both titles and notices use the same byte budget. Cut between characters.
static size_t titleLength(const CString &encoded) {
    size_t length = std::min<size_t>(encoded.length(), USER_BROWSER_TITLE_MAX);
    while (length < encoded.length() && length && (encoded.data()[length] & 0xc0) == 0x80)
        --length;
    return length;
}

bool browserNotice(const String &text) {
    auto encoded = text.simplifyWhiteSpace(isASCIIWhitespace<char16_t>).utf8();
    size_t length = titleLength(encoded);
    return length && !sos2_browser_notice(encoded.data(), length);
}

bool browserOpen(const URL &url) {
    if (!valid(url) || url.isAboutBlank()) return false;
    auto encoded = url.string().utf8();
    return encoded.length() <= USER_BROWSER_URL_MAX &&
           !sos2_browser_open(encoded.data(), encoded.length());
}

void browserBack(WebCore::Page &page) {
    auto frame = page.localMainFrame();
    if (!frame || !frame->document()) return;
    if (!returnsToCurrent(*frame)) {
        page.backForward().goBack();
        return;
    }
    // A load still under way leaves its page showing: stopping it is enough.
    if (loading(*frame)) {
        frame->loader().stopAllLoaders();
        return;
    }
    // After a new address failed the entry is still the page before it (the
    // failure page makes none). Its address loads again, as that same entry:
    // going to the entry itself would only move within the failure page's
    // document.
    if (RefPtr item = page.backForward().currentItem()) load(*frame, URL(item->url()));
}

void browserReload(WebCore::Page &page) {
    auto frame = page.localMainFrame();
    if (!frame || !frame->document()) return;
    // A loaded page reloads (a plain load of an address with a fragment
    // would only scroll to it). One that failed or is still loading is
    // tried again, and a form's result is fetched without sending the
    // form again.
    auto *loader = frame->loader().documentLoader();
    if (failure(*frame).url.isEmpty() && !loading(*frame) && loader &&
        loader->request().httpMethod() == "GET"_s) {
        frame->loader().reload();
        return;
    }
    URL target = displayedURL(*frame);
    if (valid(target)) load(*frame, WTF::move(target));
}

void publishBrowserState(WebCore::Page &page) {
    auto frame = page.localMainFrame();
    if (!frame || !frame->document()) return;
    String url = displayedURL(*frame).string(), name = frame->document()->title();
    if (url == shownURL && name == shownTitle) return;
    user_browser_state state{};
    auto encoded = url.utf8(), title = name.utf8();
    // One too long to keep is not published: cut, it would open another page
    // when the desktop, short of memory, stops this one and starts it again at
    // its address. Without one it lets the page be. Its beginning serves a
    // page without a title.
    if (encoded.length() <= USER_BROWSER_URL_MAX)
        memcpy(state.url, encoded.data(), encoded.length());
    else if (!title.length()) title = encoded;
    size_t length = titleLength(title);
    memcpy(state.title, title.data(), length);
    if (sos2_browser_state(&state)) return;
    shownURL = url;
    shownTitle = name;
}
}
