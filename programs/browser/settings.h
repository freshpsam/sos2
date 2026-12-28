#pragma once
#include <string>

namespace WebCore {
class Settings;
}

namespace SOS2 {
// Every page's settings, the shared workers' pages' included
// (workers/shared_workers.cpp).
void applySettings(WebCore::Settings &);

// The sos2.jsc= boot argument's options (user_start.options) for
// JavaScriptCore, such as useDFGJIT=false (LLInt and the baseline JIT),
// useJIT=false (LLInt alone) or, on ARM32, whose JIT is off without it,
// useJIT=true, less the browser's own: testRunner=true, which
// tests/wpt/run.py passes, makes every page a test runner's, as WebKit's are:
// scripts open windows without a tap, every new window is a popup of the
// card's, one without an opener too, and a new document in the card's own
// page closes those the last test left open.
std::string engineOptions();
bool isTestRunner();
}
