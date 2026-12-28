#pragma once

namespace WebCore {
struct PageConfiguration;
}

namespace SOS2 {
// A window's loads, new windows and session history.
void configureNavigation(WebCore::PageConfiguration &);
// The loads of a page that a worker has to itself (createWorkerPage,
// workers/shared_workers.h).
void configureWorkerNavigation(WebCore::PageConfiguration &);
}
