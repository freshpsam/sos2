#pragma once
#include <wtf/Ref.h>

namespace WebCore {
class Page;
class Settings;
}

namespace SOS2 {
// Every page's settings (web_main.cpp).
void applySettings(WebCore::Settings &);
// Shared workers, in the page's own process (web_workers.cpp).
void installSharedWorkers();
// The page of a worker that no document runs, a shared or a service worker,
// as WebKit's web process makes one for either.
Ref<WebCore::Page> createWorkerPage();
}
