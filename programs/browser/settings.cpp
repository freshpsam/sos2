#include "config.h"
#include "settings.h"
#include <WebCore/Settings.h>
#include <sos2/system.h>
#include <algorithm>
#include <string_view>

namespace SOS2 {
using namespace WebCore;

void applySettings(Settings &settings) {
    settings.setScriptEnabled(true);
    settings.setLoadsImagesAutomatically(true);
    // A form with invalid controls (an empty required field) does not submit;
    // the first takes the focus. WebCore's default, off, submitted it anyway.
    settings.setInteractiveFormValidationEnabled(true);
    // WebGL 1 and 2, drawn on the CPU or on the phones' GPUs
    // (GraphicsContextGLSOS2 in the WebKit port).
    settings.setWebGLEnabled(true);
    // Pages never zoom, so the visual viewport is always the layout viewport.
    // With WebCore's visual-viewport mode on, each scroll step moves the layout
    // viewport and lays out and repaints every fixed-position element; without
    // it they are only moved. The viewport patch still reports the layout
    // viewport where the page is scrolled to, for intersection observers.
    settings.setVisualViewportEnabled(false);
    settings.setHiddenPageDOMTimerThrottlingEnabled(true);
    settings.setHiddenPageCSSAnimationSuspensionEnabled(true);
    settings.setLocalStorageEnabled(true);
    settings.setSessionStorageEnabled(true);
    // navigator.clipboard writes the system's clipboard in a tap, as
    // execCommand("copy") does (the port's PasteboardSOS2.cpp); its reads
    // ask for paste access, which the editor client refuses, as when
    // Safari's paste prompt is dismissed.
    settings.setAsyncClipboardAPIEnabled(true);
    // A frame from another origin than its page's gets storage of its own for
    // that page, kept in memory, as in WebKit (storage/storage.cpp's transient
    // namespace).
    settings.setStorageBlockingPolicy(StorageBlockingPolicy::BlockThirdParty);
    // The web features WPE WebKit or Safari turn on (UnifiedWebPreferences.yaml's
    // WebKit defaults) and WebCore's own defaults leave off.
    settings.setShouldRespectImageOrientation(true);
    settings.setAltitudeAngleEnabled(true);
    settings.setAzimuthAngleEnabled(true);
    settings.setEnableElementCurrentCSSZoom(true);
    settings.setCanvasColorSpaceEnabled(true);
    settings.setCSSDPropertyEnabled(true);
    settings.setMoveBeforeEnabled(true);
    settings.setOffscreenCanvasEnabled(true);
    settings.setOffscreenCanvasInWorkersEnabled(true);
    // Through SYS_AUDIO, decoding with FFmpeg (platform/audio/sos2 in the
    // WebKit port).
    settings.setWebAudioEnabled(true);
    // WebCodecs' audio decoders are on by default; its video ones decode
    // H.264, VP8 and VP9 with FFmpeg (platform/graphics/sos2).
    settings.setWebCodecsVideoEnabled(true);
    // video.requestVideoFrameCallback(), called for every frame shown, of a
    // MediaSource's video or a file's.
    settings.setRequestVideoFrameCallbackEnabled(true);
    // <input type=checkbox switch>, as in Safari: a switch the port paints in
    // the Adwaita theme (platform/graphics/adwaita/SwitchAdwaita.cpp).
    settings.setSwitchControlEnabled(true);
    // Suggestions under a text field (the browser's panel, panels/suggestions.h)
    // and a colour control's first swatches, as in GTK's and Apple's WebKit.
    settings.setDataListElementEnabled(true);
    settings.setLazyImageLoadingEnabled(true);
    settings.setLazyIframeLoadingEnabled(true);
    settings.setNavigationAPIEnabled(true);
    // screen.orientation, always landscape (input.cpp); WebKit leaves its
    // locking off, as here.
    settings.setScreenOrientationAPIEnabled(true);
    // The Cache API, navigator.storage and the origin private file system
    // (storage/caches.cpp, storage/filesystem.cpp).
    settings.setCacheAPIEnabled(true);
    settings.setStorageAPIEnabled(true);
    settings.setStorageAPIEstimateEnabled(true);
    // Clear-Site-Data: the network code clears what a response names
    // (network/http_cache.cpp), WebCore its prefetches and back-forward pages.
    settings.setClearSiteDataHTTPHeaderEnabled(true);
    settings.setFileSystemEnabled(true);
    settings.setAccessHandleEnabled(true);
    settings.setFileSystemWritableStreamEnabled(true);
    // Handles cloned through postMessage() and kept in IndexedDB.
    settings.setFileSystemHandleSerializationEnabled(true);
    settings.setUserActivationAPIEnabled(true);
    settings.setVisualViewportAPIEnabled(true);
    settings.setCompressionStreamEnabled(true);
    settings.setDataTransferItemsEnabled(true);
    settings.setGenericCueAPIEnabled(true);
    settings.setScreenWakeLockAPIEnabled(true);
    // Notifications' as the person answered (workers/notifications.h), the
    // others "prompt", as WPE's do when its application does not answer.
    settings.setPermissionsAPIEnabled(true);
    // A link's download attribute saves its target (network/downloads.h).
    settings.setDownloadAttributeEnabled(true);
    // A file control with webkitdirectory takes a folder's files, its
    // folders' included (panels/files.h).
    settings.setDirectoryUploadEnabled(true);
    // The media engine answers as MediaSource.isTypeSupported does
    // (MediaPlayerPrivateSOS2.cpp).
    settings.setMediaCapabilitiesEnabled(true);
    settings.setMediaCapabilitiesExtensionsEnabled(true);
    // Sent as keepalive loads, as WebKit's network process sends them
    // (network/strategies.cpp).
    settings.setBeaconAPIEnabled(true);
    // In this process, each on a page of its own (workers/shared_workers.cpp).
    settings.setSharedWorkerEnabled(true);
    // In this process, each on a page of its own; the registrations are files
    // that every page process reads (workers/service_worker_registrations.cpp).
    settings.setServiceWorkersEnabled(true);
    // Static routes (InstallEvent.addRoutes), as on Apple's systems; WebCore
    // turns navigation preload on itself.
    settings.setServiceWorkerInstallEventEnabled(true);
    // In the page's view (NativeChromeClient).
    settings.setFullScreenEnabled(true);
    settings.setCrossOriginOpenerPolicyEnabled(true);
    settings.setCrossOriginEmbedderPolicyEnabled(true);
    settings.setCSSScrollbarColorEnabled(true);
    settings.setCSSFontVariantEmojiEnabled(true);
    settings.setCSSTextTransformMathAutoEnabled(true);
    settings.setCoreMathMLEnabled(true);
    // Scoped custom element registries (new CustomElementRegistry(), given to
    // attachShadow() or createElement()): shipped in Safari, though WebKit
    // turns them on for Apple's ports alone.
    settings.setScopedCustomElementRegistryEnabled(true);
    // Observables (new Observable(), subscribe(), its operators and
    // EventTarget.when()): WebKit's implementation is marked testable and off
    // by default.
    settings.setObservableEnabled(true);
    // Features WebKit has written and keeps off by default (UnifiedWebPreferences.yaml
    // marks them developer, testable or preview): reflection of the ARIA
    // attributes that take keywords (ariaChecked and the like, limited to
    // their keywords), color-layers(), ident(), random-item(), the canvas's
    // beginLayer(), a shadow root's referenceTarget, @font-face's metric
    // overrides, overflow-clip-margin and popover="hint".
    settings.setEnumeratedARIAAttributeReflectionEnabled(true);
    settings.setCSSColorLayersEnabled(true);
    settings.setCSSIdentFunctionEnabled(true);
    settings.setCSSRandomItemFunctionEnabled(true);
    settings.setCanvasLayersEnabled(true);
    settings.setShadowRootReferenceTargetEnabled(true);
    settings.setCSSFontFaceMetricOverrideDescriptorsEnabled(true);
    settings.setCSSOverflowClipMarginEnabled(true);
    settings.setPopoverHintEnabled(true);
#if ENABLE(WEBASSEMBLY)
    // import source from a .wasm file.
    settings.setWebAssemblyESMIntegrationEnabled(true);
#endif
    // The date, time and colour controls Safari on an iPhone has. A date or
    // time control is a row of fields, as on a Mac: digits from the keyboard
    // (input.cpp) fill the field in focus, and '/', '-', ':' or an arrow
    // moves to the next. A colour is chosen on the browser's own panel
    // (panels/color.h).
    settings.setDateTimeInputsEditableComponentsEnabled(true);
    settings.setInputTypeDateEnabled(true);
    settings.setInputTypeTimeEnabled(true);
    settings.setInputTypeDateTimeLocalEnabled(true);
    settings.setInputTypeMonthEnabled(true);
    settings.setInputTypeWeekEnabled(true);
    settings.setInputTypeColorEnabled(true);
    settings.setInputTypeColorEnhancementsEnabled(true);
    settings.setTextAreasAreResizable(true);
    settings.setNeedsSiteSpecificQuirks(true);
    settings.setDefaultFontSize(18);
    settings.setDefaultFixedFontSize(16);
    settings.setStandardFontFamily("DejaVu Serif"_s);
    settings.setSerifFontFamily("DejaVu Serif"_s);
    settings.setSansSerifFontFamily("DejaVu Sans"_s);
    settings.setFixedFontFamily("DejaVu Sans Mono"_s);
    settings.setCursiveFontFamily("DejaVu Sans"_s);
    settings.setFantasyFontFamily("DejaVu Sans"_s);
}

// Whether the options held testRunner=true.
static bool testRunner;

bool isTestRunner() { return testRunner; }

std::string engineOptions() {
    std::string result;
    auto *options = reinterpret_cast<const char *>(sos2_start()->options);
    std::string_view rest = options ? options : "";
    while (!rest.empty()) {
        size_t end = std::min(rest.find_first_of(", \t"), rest.size());
        auto option = rest.substr(0, end);
        rest.remove_prefix(std::min(end + 1, rest.size()));
        if (option == "testRunner=true") testRunner = true;
        else if (!option.empty()) result.append(option).append(" ");
    }
    return result;
}
}
