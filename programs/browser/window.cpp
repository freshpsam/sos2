#include "config.h"
#include "window.h"
#include "desktop.h"
#include "navigation.h"
#include "settings.h"
#include "view.h"
#include "browser/network/network.h"
#include "browser/panels/color.h"
#include "browser/panels/dialogs.h"
#include "browser/panels/files.h"
#include "browser/panels/panel.h"
#include "browser/panels/suggestions.h"
#include "browser/storage/storage.h"
#include "browser/workers/notifications.h"
#include "browser/workers/shared_workers.h"
#include <WebCore/CaptionUserPreferences.h>
#include <WebCore/ColorChooser.h>
#include <WebCore/DataListSuggestionPicker.h>
#include <WebCore/Document.h>
#include <WebCore/DocumentFullscreen.h>
#include <WebCore/DocumentPage.h>
#include <WebCore/DocumentView.h>
#include <WebCore/EmptyClients.h>
#include <WebCore/FallbackPopupMenu.h>
#include <WebCore/FrameLoader.h>
#include <WebCore/FrameTree.h>
#include <WebCore/HTMLSelectElement.h>
#include <WebCore/LocalFrame.h>
#include <WebCore/LocalFrameInlines.h>
#include <WebCore/LocalFrameView.h>
#include <WebCore/NavigationAction.h>
#include <WebCore/NodeDocument.h>
#include <WebCore/PageConfiguration.h>
#include <WebCore/PageGroup.h>
#include <WebCore/Settings.h>
#include <WebCore/StorageNamespaceProvider.h>
#include <WebCore/WindowFeatures.h>
#include <pal/SessionID.h>
#include <wtf/RunLoop.h>
#include <algorithm>
#include <sos2.h>

namespace SOS2 {
using namespace WebCore;

Vector<std::unique_ptr<Window>> &windows = *new Vector<std::unique_ptr<Window>>;
// Closed ones whose pages a task still holds (reapWindows).
static Vector<std::unique_ptr<Window>> &closedWindows = *new Vector<std::unique_ptr<Window>>;
Window *front;
// The one the view shows, or is to show once painted: showFront brings the
// one in front there. None once it closed.
static Window *shown;
// At most this many at once: a script's window.open beyond them gets null.
static constexpr size_t maxWindows = 16;

// The desktop's last focus and surface events, which every window takes:
// only the one in front has the focus, and each view has the rows in view
// (Input::handle). A new window takes them too.
static user_event focusEvent, surfaceEvent;

void focusWindows(const user_event &event) {
    focusEvent = event;
    for (size_t i = 0; i < windows.size(); ++i) {
        auto focus = event;
        if (windows[i].get() != front) focus.flags &= ~USER_EVENT_FOCUSED;
        windows[i]->input->handle(focus);
    }
}

void resizeWindows(const user_event &event) {
    surfaceEvent = event;
    for (size_t i = 0; i < windows.size(); ++i) windows[i]->input->handle(event);
}

// A script's focus(), a new popup, or Switch.
static void bringToFront(Window &window) {
    if (!window.closing) front = &window;
}

// A popup's window.close(), Close, or the test runner's: the main loop lets
// its page go once the task that closed it ends (reapWindows). Its opener
// comes to the front if it was, or else the card's own page.
static void closePopup(Window &window) {
    if (!window.popup || window.closing) return;
    window.closing = true;
    if (front != &window) return;
    auto *next = window.opener;
    front = next && !next->closing ? next : windows[0].get();
}

Page *pageInFront() { return front ? front->page.get() : nullptr; }

unsigned windowCount() { return windows.size(); }

bool popupInFront() { return front && front->popup; }

// The next window in the order they opened.
void switchWindow() {
    size_t index = windows.findIf([](auto &window) { return window.get() == front; });
    for (size_t step = 1; index != notFound && step < windows.size(); ++step) {
        auto &window = *windows[(index + step) % windows.size()];
        if (!window.closing) return bringToFront(window);
    }
}

// As a browser closes a window: its page may ask first (beforeunload).
void closePopupInFront() {
    if (!front || !front->popup) return;
    auto &window = *front;
    if (RefPtr frame = window.page->localMainFrame(); frame && !frame->loader().shouldClose())
        return;
    closePopup(window);
}

int rowsInView() {
    RefPtr frame = front->page->localMainFrame();
    auto *view = frame ? frame->view() : nullptr;
    return view ? std::min(view->height(), viewRect.height()) : viewRect.height();
}

// A script's dialog holds its script until the panel closes, and nothing
// else of the page runs meanwhile, as in WebKit, whose web process waits
// for its UI process's answer: no timers, loads or frames, and no input
// but the panel's and the rows in view. The side bar's buttons do
// nothing; focus changes and the desktop's commands wait for the script.
static void waitForDialog(View &view) {
    view.presenter.setEnabled(false);
    int height = rowsInView();
    while (dialogOpen()) {
        if (view.visible) view.cover(*front->page, height);
        user_event events[64];
        int received = sos2_event_read(events, 64, USER_THREAD_WAIT_FOREVER);
        if (received < 0) return;
        for (int i = 0; i < received; ++i) {
            auto event = events[i];
            if (event.type == USER_EVENT_FOCUS || event.type == USER_EVENT_RESET) {
                RunLoop::mainSingleton().dispatch([event] { focusWindows(event); });
            } else if (event.type == USER_EVENT_SURFACE) {
                view.visible = event.y > 0;
                if (view.visible) height = std::min(int(event.y), viewRect.height());
                if (view.visible && view.bar.route(event, *front->page))
                    RunLoop::mainSingleton().dispatch([event] { resizeWindows(event); });
            } else if (event.type == USER_EVENT_KEY) {
                Panel::handle(event, viewRect.width(), height);
            } else if (event.type == USER_EVENT_POINTER || event.type == USER_EVENT_WHEEL) {
                bool press = event.type == USER_EVENT_WHEEL ||
                             (event.code == 1 && (event.flags & USER_EVENT_DOWN));
                if (press && event.x < barWidth) continue;
                event.x -= barWidth;
                Panel::handle(event, viewRect.width(), height);
            }
        }
    }
    // A gesture the page had (a press that asked) ends with the panel's,
    // once the script is done.
    RunLoop::mainSingleton().dispatch([] {
        user_event cancel{};
        cancel.type = USER_EVENT_POINTER;
        cancel.flags = USER_EVENT_CANCEL;
        front->input->handle(cancel);
    });
}

class NativeChromeClient final : public EmptyChromeClient {
    WTF_DEPRECATED_MAKE_FAST_ALLOCATED(NativeChromeClient);
    View &view;
    Window &window;
    // Where the page was scrolled when an element went fullscreen.
    ScrollPosition beforeFullscreen;

    LayerCompositor &compositor() const { return window.compositor; }
    bool composited() const { return window.compositor.active(); }
    // Whether the view is the window's: those behind leave it alone.
    bool shown() const { return front == &window; }

public:
    NativeChromeClient(View &view, Window &window) : view(view), window(window) { }

    // The page is a browser's own, not a utility page as WebCore takes one
    // with an empty client for (an SVG image's), whose SVG animations never
    // start.
    bool isEmptyChromeClient() const final { return false; }

    // While composited, layer invalidations reach the compositor instead.
    void invalidateContentsAndRootView(const IntRect &rect) final {
        if (shown() && !composited()) view.invalidate(rect);
    }

    void invalidateContentsForSlowScroll(const IntRect &rect) final {
        if (shown() && !composited()) view.invalidate(rect);
    }

    void scroll(const IntSize &delta, const IntRect &rect, const IntRect &clip) final {
        if (!shown()) return;
        if (composited()) view.hintScroll(delta, rect, clip);
        else view.scroll(delta, rect, clip);
    }

    // Keyboard focus reaches form controls and links.
    KeyboardUIMode keyboardUIMode() final {
        return static_cast<KeyboardUIMode>(KeyboardAccessFull | KeyboardAccessTabsToLinks);
    }

    bool scheduleRenderingUpdate() final {
        window.updatePending = true;
        return true;
    }

    void triggerRenderingUpdate() final { window.updatePending = true; }

    GraphicsLayerFactory *graphicsLayerFactory() const final { return &compositor().factory(); }

    RefPtr<ColorChooser> createColorChooser(ColorChooserClient &client, const Color &color) final {
        return createColorPicker(client, color);
    }

    // A script's window (window.open, after WebCore's popup blocker) or a
    // link's or form's (dispatchCreatePage, navigation.cpp). With an
    // opener, a popup over this window (Window), which the script gets;
    // without, its address in a new page of the desktop's, and the script
    // gets null. A sandbox that passes to the windows its page opens goes
    // with the popup; a page of the desktop's could not take it. The test
    // runner's are all popups, which go with its tests: a page of the
    // desktop's would hide the runner's.
    RefPtr<Page> createWindow(LocalFrame &frame, const String &name,
                              const WindowFeatures &features,
                              const NavigationAction &action) final {
        RefPtr document = frame.document();
        SandboxFlags sandbox;
        if (document && document->isSandboxed(SandboxFlag::PropagatesToAuxiliaryBrowsingContexts))
            sandbox = document->sandboxFlags();
        bool noOpener = features.wantsNoOpener();
        if (noOpener && !isTestRunner()) {
            if (sandbox.isEmpty()) browserOpen(action.url());
            return nullptr;
        }
        if (windows.size() >= maxWindows) return nullptr;
        auto &popup = openWindow(view, noOpener ? nullptr : &frame, name, sandbox);
        popup.popup = true;
        popup.opener = noOpener ? nullptr : &window;
        bringToFront(popup);
        return popup.page;
    }

    // A popup's opener focusing it (or a script with a tap), which brings
    // it to the front; window.close() on a popup (LocalDOMWindow::close
    // lets a script close only a window a script opened).
    void focus() final { bringToFront(window); }

    void closeWindow() final { closePopup(window); }

    // A select element's menu (HTMLSelectElement::showPopup, the one caller):
    // WebKit's own, in the page, which WPE shows when its embedder has none.
    RefPtr<PopupMenu> createPopupMenu(PopupMenuClient &client) const final {
        return FallbackPopupMenu::create(static_cast<HTMLSelectElement &>(client));
    }

    RefPtr<DataListSuggestionPicker>
    createDataListSuggestionPicker(DataListSuggestionsClient &client) final {
        return createSuggestionPicker(client);
    }

    bool canShowDataListSuggestionLabels() const final { return true; }

    // A script's alert, confirm and prompt, and the question before a page
    // with unsaved changes goes (panels/dialogs.h): the script waits for the
    // answer, as in other browsers.
    DialogResult runDialog(const String &message, Vector<String> &&buttons,
                           std::optional<String> &&field = std::nullopt) {
        openDialog(message, WTF::move(buttons), WTF::move(field));
        waitForDialog(view);
        return dialogResult();
    }

    void runJavaScriptAlert(LocalFrame &, const String &message) final {
        runDialog(message, {"OK"_s});
    }

    bool runJavaScriptConfirm(LocalFrame &, const String &message) final {
        return runDialog(message, {"CANCEL"_s, "OK"_s}).accepted;
    }

    bool runJavaScriptPrompt(LocalFrame &, const String &message, const String &defaultValue,
                             String &result) final {
        auto answer = runDialog(message, {"CANCEL"_s, "OK"_s},
                                defaultValue.isNull() ? emptyString() : defaultValue);
        result = answer.text;
        return answer.accepted;
    }

    bool canRunBeforeUnloadConfirmPanel() final { return true; }

    // Browsers ask before a page goes in their own words, not the page's.
    bool runBeforeUnloadConfirmPanel(String &&, LocalFrame &) final {
        return runDialog("Leave this page? Changes you made may not be saved."_s,
                         {"STAY"_s, "LEAVE"_s})
            .accepted;
    }

    // A file control's chooser (panels/files.h), which answers the control
    // when it closes; the page goes on meanwhile.
    void runOpenPanel(LocalFrame &frame, FileChooser &chooser) final {
        openFileChooser(chooser, frame.document());
    }

    void attachRootGraphicsLayer(LocalFrame &, GraphicsLayer *layer) final {
        bool wasActive = compositor().active();
        compositor().setRoot(layer);
        // Leaving compositing repaints the whole view directly; entering it
        // drops direct-paint damage and its pending refinement, since the
        // compositor draws everything.
        if (shown() && wasActive && !layer) view.invalidate(viewRect);
        if (shown() && !wasActive && layer) {
            view.damage = Region();
            view.refineAfter = {};
        }
        window.updatePending = true;
    }

    // Composite for animated transforms and opacity, for video, whose
    // frames the compositor draws without repainting the page, and for a
    // canvas that its page draws on frame after frame
    // (HTMLCanvasElement::noteRedraw), which then repaints nothing beneath
    // it. will-change and backdrop filters composite regardless; fixed and
    // overflow scrolling stay painted.
    CompositingTriggerFlags allowedCompositingTriggers() const final {
        return AnimationTrigger | AnimatedOpacityTrigger | VideoTrigger | CanvasTrigger;
    }

    // Fullscreen is the page's view filled with the element (WebCore's
    // :fullscreen style), as WebKit's WebFullScreenManager enters it but
    // without a window of its own; the top bar stays. A video's
    // webkitEnterFullscreen() comes here too. Leaving, the page scrolls back
    // to where it was.
    bool supportsFullScreenForElement(const Element &, bool) final { return true; }

    void enterFullScreenForElement(Element &element,
                                   HTMLMediaElementEnums::VideoFullscreenMode mode,
                                   CompletionHandler<void(ExceptionOr<void>)> &&willEnter,
                                   CompletionHandler<bool(bool)> &&didEnter) final {
        Ref document = element.document();
        // Where the page was before the first element went fullscreen: a
        // nested one, or the one DocumentFullscreen enters again on its exit,
        // finds the page laid out for fullscreen.
        if (auto *main = document->mainFrameDocument();
            main && main->view() && !main->fullscreen().fullscreenElement())
            beforeFullscreen = main->view()->scrollPosition();
        auto result = document->fullscreen().willEnterFullscreen(element, mode);
        bool entered = !result.hasException();
        willEnter(WTF::move(result));
        if (entered) document->updateLayout();
        didEnter(entered);
    }

    void exitFullScreenForElement(Element *element, CompletionHandler<void()> &&done) final {
        if (!element) return done();
        Ref document = element->document();
        auto *main = document->mainFrameDocument();
        RefPtr view = main ? main->view() : nullptr;
        if (!document->fullscreen().willExitFullscreen()) return done();
        done();
        if (view) {
            view->forceLayout();
            view->setScrollPosition(beforeFullscreen);
        }
    }
};

Window &openWindow(View &view, LocalFrame *opener, const String &name, SandboxFlags sandbox) {
    windows.append(std::make_unique<Window>());
    auto &window = *windows.last();
    // An identifier gives the page a media session manager, without which
    // media elements never start playing.
    auto configuration = pageConfigurationWithEmptyClients(PageIdentifier::generate(),
                                                           PAL::SessionID::defaultSessionID());
    configuration.chromeClient = makeUniqueRef<NativeChromeClient>(view, window);
    configureInput(configuration);
    configureNavigation(configuration);
    configureNetwork(configuration);
    configureStorage(configuration);
    configureChannels(configuration);
    std::get<PageConfiguration::LocalMainFrameCreationParameters>(
        configuration.mainFrameCreationParameters)
        .effectiveSandboxFlags = sandbox;
    configuration.mainFrameOpener = opener;
    window.page = Page::create(WTF::move(configuration));
    auto &page = *window.page;
    // The card's windows find each other by name (FrameTree::find), as
    // WebKit's pages do in their shared group.
    page.setGroupName("SOS2"_s);
    // Its session storage starts as a copy of its opener's.
    if (RefPtr openerPage = opener ? opener->page() : nullptr)
        openerPage->storageNamespaceProvider().cloneSessionStorageNamespaceForPage(*openerPage,
                                                                                   page);
    // Each CSS pixel is deviceScale of the surface's (scale.h).
    if (deviceScale != 1) page.setDeviceScaleFactor(deviceScale);
    // WebCore takes a page's notifications as given (Document::notificationClient).
    provideNotifications(page);
    auto &settings = page.settings();
    applySettings(settings);
    // WebCore's popup blocker lets window.open through only in a tap.
    if (isTestRunner()) settings.setJavaScriptCanOpenWindowsAutomatically(true);
    // A media element shows its <track default> of subtitles or captions, and
    // so loads it, as the HTML standard's automatic selection has it and other
    // browsers do; it also shows subtitles in the reader's language under
    // sound in another. WebCore's own preferences show forced subtitles alone
    // (only Apple's builds read a system setting).
    page.group().ensureCaptionPreferences().setCaptionDisplayMode(
        CaptionUserPreferences::CaptionDisplayMode::Automatic);
    RefPtr frame = page.localMainFrame();
    if (!name.isEmpty()) frame->tree().setSpecifiedName(AtomString(name));
    frame->setView(LocalFrameView::create(*frame, viewRect.size()));
    frame->init();
    window.input = std::make_unique<Input>(page);
    if (surfaceEvent.type) window.input->handle(surfaceEvent);
    return window;
}

// Lets closed popups go, as WebKit's WebPage::close does: the main frame
// detaches, unloading its document, and the page's render trees go. A
// window's compositor waits for its page, whose layers point to it, while a
// task still holds the page; the presenter's thread leaves it first.
void reapWindows(View &view) {
    // The test runner's popups go once the card's own page has a new
    // document: a test's results went with the last.
    static std::optional<ScriptExecutionContextIdentifier> firstDocument;
    if (RefPtr document = windows[0]->page->localMainFrame()->document()) {
        if (isTestRunner() && firstDocument && *firstDocument != document->identifier())
            for (size_t i = 1; i < windows.size(); ++i) closePopup(*windows[i]);
        firstDocument = document->identifier();
    }
    for (size_t i = 1; i < windows.size();) {
        if (!windows[i]->closing) {
            ++i;
            continue;
        }
        auto window = std::exchange(windows[i], nullptr);
        windows.removeAt(i);
        if (shown == window.get()) {
            shown = nullptr;
            std::lock_guard surfaceGuard(surfaceLock());
            view.presenter.setCompositor(nullptr);
        }
        for (auto &other : windows)
            if (other->opener == window.get()) other->opener = nullptr;
        Ref page = *std::exchange(window->page, nullptr);
        window->input = nullptr;
        closeStorage(page);
        page->setIsClosing();
        if (RefPtr frame = page->localMainFrame()) frame->loader().detachFromParent();
        page->destroyRenderTrees();
        window->closedPage = page.get();
        closedWindows.append(WTF::move(window));
    }
    closedWindows.removeAllMatching([](auto &window) { return !window->closedPage; });
}

// A window comes to the front: a panel goes with the window that opened it,
// and the view is painted whole. The front one takes the focus and the video
// presenter.
void showFront(View &view) {
    if (shown == front) return;
    shown = front;
    Panel::dismiss();
    if (focusEvent.type) focusWindows(focusEvent);
    view.show(front->compositor);
    front->updatePending = true;
}
}
