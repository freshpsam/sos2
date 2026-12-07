#include "config.h"
#include "PlatformScreenSOS2.h"
#include "PlatformScreen.h"
#include "DestinationColorSpace.h"
#include "FloatRect.h"
// Last: the native ABI header defines generic macros (USER_FILE_READ, SYS_*).
#include <user_abi.h>

namespace WebCore {
// The screen is the page's view, so screen.width and screen.height, the
// device-width and device-height media queries, and innerWidth and
// innerHeight agree. The browser program gives the view's width
// (setScreenWidthSOS2) before it creates its page.
static float viewWidth;

void setScreenWidthSOS2(unsigned width) { viewWidth = width; }

static FloatRect pageScreen() { return {0, 0, viewWidth, USER_SURFACE_HEIGHT}; }

int screenDepth(Widget *) { return 24; }

int screenDepthPerComponent(Widget *) { return 8; }

bool screenIsMonochrome(Widget *) { return false; }

bool screenHasInvertedColors() { return false; }

FloatRect screenRect(Widget *) { return pageScreen(); }

FloatRect screenAvailableRect(Widget *) { return pageScreen(); }

bool screenSupportsExtendedColor(Widget *) { return false; }

DestinationColorSpace screenColorSpace(Widget *) { return DestinationColorSpace::SRGB(); }
}
