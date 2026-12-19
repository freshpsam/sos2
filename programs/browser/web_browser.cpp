#include "config.h"
#include "web_browser.h"
#include "web_content.h"
#include <WebCore/Document.h>
#include <WebCore/DocumentView.h>
#include <WebCore/DocumentLoader.h>
#include <WebCore/DocumentPage.h>
#include <WebCore/FrameLoader.h>
#include <WebCore/FrameLoadRequest.h>
#include <WebCore/FrameDestructionObserverInlines.h>
#include <WebCore/BackForwardController.h>
#include <WebCore/HistoryItem.h>
#include <WebCore/LocalFrame.h>
#include <WebCore/LocalFrameInlines.h>
#include <WebCore/Page.h>
#include <sos2/system.h>
#include <wtf/text/CString.h>
#include <wtf/Vector.h>
#include <wtf/WeakHashMap.h>
#include <algorithm>
#include <cstring>

namespace SOS2 {
using namespace WTF;
// Back goes through the page's session history (SessionHistory in
// web_navigation.cpp), which keeps no documents: the entry loads again.
// Each window's (web_main.cpp) address that failed, shown in place of its
// error page's.
static WeakHashMap<WebCore::Page, String> failedURLs;
static bool forcePublish = false;
static user_browser_state previous{};
static bool backAvailable = false;

static bool valid(const URL &url) {
    return url.isValid() && (url.protocolIsInHTTPFamily() || url.isAboutBlank()) &&
           url.user().isEmpty() && url.password().isEmpty() &&
           url.string().utf8().length() <= USER_BROWSER_URL_MAX;
}

static String failedURL(WebCore::LocalFrame &frame) {
    auto *page = frame.page();
    return page ? failedURLs.get(*page) : String();
}

URL initialBrowserURL(WebCore::Page &page) {
    URL result("about:blank"_s);
    user_browser_command command{};
    if (sos2_browser_command(&command) > 0 && command.action == USER_BROWSER_NAVIGATE) {
        URL candidate(String::fromUTF8(command.url));
        if (valid(candidate)) result = WTF::move(candidate);
        else {
            failedURLs.set(page, String::fromUTF8(command.url));
            result = URL("about:blank"_s);
        }
    }
    return result;
}

void browserFailed(WebCore::LocalFrame &frame, const URL &url) {
    if (auto *page = frame.page()) failedURLs.set(*page, url.string());
}

void browserCommitted(WebCore::LocalFrame &frame) {
    auto *page = frame.page();
    // An internal failure document must not replace the last requested address.
    if (!page || (frame.document()->url().isAboutBlank() && !failedURL(frame).isEmpty())) return;
    failedURLs.remove(*page);
}

static URL displayedURL(WebCore::LocalFrame &frame) {
    auto *provisional = frame.loader().provisionalDocumentLoader();
    if (provisional && !provisional->url().isAboutBlank()) return provisional->url();
    auto failed = failedURL(frame);
    return failed.isEmpty() ? frame.document()->url() : URL(failed);
}

// While an address loads, or after it failed, Back returns to the entry still
// current, the page it left; else to the one before.
static bool returnsToCurrent(WebCore::LocalFrame &frame) {
    auto *provisional = frame.loader().provisionalDocumentLoader();
    return !failedURL(frame).isEmpty() || (provisional && !provisional->url().isAboutBlank());
}

static bool canGoBack(WebCore::Page &page, WebCore::LocalFrame &frame) {
    if (returnsToCurrent(frame)) return page.backForward().currentItem();
    return page.backForward().canGoBackOrForward(-1);
}

static void load(WebCore::LocalFrame &frame, URL &&target) {
    if (auto *page = frame.page()) failedURLs.remove(*page);
    frame.loader().load(
        WebCore::FrameLoadRequest(frame, WebCore::ResourceRequest(WTF::move(target))));
}

bool browserCanGoBack() { return backAvailable; }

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
    user_browser_command command{};
    command.action = USER_BROWSER_NAVIGATE;
    auto encoded = url.string().utf8();
    memcpy(command.url, encoded.data(), encoded.length());
    return !sos2_browser_open(&command);
}

void browserBack(WebCore::Page &page) {
    auto frame = page.localMainFrame();
    if (!frame || !frame->document()) return;
    if (!returnsToCurrent(*frame)) {
        page.backForward().goBack();
        return;
    }
    // A load still under way leaves its page showing: stopping it is enough.
    if (failedURL(*frame).isEmpty()) {
        frame->loader().stopAllLoaders();
        return;
    }
    // After a failure the entry is still the page before it (the failure page
    // makes none). Its address loads again, as that same entry: going to the
    // entry itself would only move within the failure page's document.
    if (RefPtr item = page.backForward().currentItem()) load(*frame, URL(item->url()));
}

void browserReload(WebCore::Page &page) {
    auto frame = page.localMainFrame();
    if (!frame || !frame->document()) return;
    // A loaded page reloads (a plain load of an address with a fragment
    // would only scroll to it). One that failed or is still loading is
    // tried again, and a form's result is fetched without sending the
    // form again.
    auto *provisional = frame->loader().provisionalDocumentLoader();
    auto *loader = frame->loader().documentLoader();
    if (failedURL(*frame).isEmpty() && !(provisional && !provisional->url().isAboutBlank()) &&
        loader && loader->request().httpMethod() == "GET"_s) {
        frame->loader().reload();
        return;
    }
    URL target = displayedURL(*frame);
    if (valid(target)) load(*frame, WTF::move(target));
}

void handleBrowserCommands(WebCore::Page &page) {
    user_browser_command command{};
    if (sos2_browser_command(&command) <= 0) return;
    forcePublish = true;
    auto frame = page.localMainFrame();
    if (!frame || !frame->document() || command.action != USER_BROWSER_NAVIGATE) return;
    URL target(String::fromUTF8(command.url));
    if (!valid(target)) return;
    load(*frame, WTF::move(target));
}

void publishBrowserState(WebCore::Page &page) {
    auto frame = page.localMainFrame();
    if (!frame || !frame->document()) return;
    user_browser_state state{};
    URL url = displayedURL(*frame);
    backAvailable = canGoBack(page, *frame);
    auto encoded = url.string().utf8(), title = frame->document()->title().utf8();
    size_t urlLen = encoded.length();
    if (urlLen > USER_BROWSER_URL_MAX) {
        urlLen = USER_BROWSER_URL_MAX;
        while (urlLen && (static_cast<unsigned char>(encoded.data()[urlLen]) & 0xc0) == 0x80)
            --urlLen;
    }
    memcpy(state.url, encoded.data(), urlLen);
    size_t length = titleLength(title);
    memcpy(state.title, title.data(), length);
    if (forcePublish || memcmp(&previous, &state, sizeof(state))) {
        if (!sos2_browser_state(&state)) {
            previous = state;
            forcePublish = false;
        }
    }
}
}
