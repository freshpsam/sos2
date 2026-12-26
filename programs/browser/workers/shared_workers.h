#pragma once
#include <wtf/Ref.h>

namespace WebCore {
class Page;
struct PageConfiguration;
}

namespace SOS2 {
// Shared workers, in the page's own process (shared_workers.cpp).
void installSharedWorkers();
// BroadcastChannel among the process's windows, frames and workers.
void configureChannels(WebCore::PageConfiguration &);
// The page of a worker that no document runs, a shared or a service worker,
// as WebKit's web process makes one for either.
Ref<WebCore::Page> createWorkerPage();
}
