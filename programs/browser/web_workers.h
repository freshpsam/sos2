#pragma once

namespace WebCore {
class Settings;
}

namespace SOS2 {
// Every page's settings (web_main.cpp).
void applySettings(WebCore::Settings &);
// Shared workers, in the page's own process (web_workers.cpp).
void installSharedWorkers();
}
