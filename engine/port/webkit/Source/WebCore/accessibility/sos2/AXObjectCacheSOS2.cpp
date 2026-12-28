#include "config.h"
#include "AXObjectCache.h"

namespace WebCore {
void AXObjectCache::handleScrolledToAnchor(const Node &) { }

void AXObjectCache::frameLoadingEventPlatformNotification(RenderView *, AXLoadingEvent) { }

void AXObjectCache::postPlatformNotification(AccessibilityObject &, AXNotification) { }

void AXObjectCache::attachWrapper(AccessibilityObject &) { }

void AXObjectCache::nodeTextChangePlatformNotification(AccessibilityObject *, AXTextChange,
                                                       unsigned, const String &) { }

void AXObjectCache::platformHandleFocusedUIElementChanged(AccessibilityObject *,
                                                          AccessibilityObject *) { }

void AXObjectCache::platformPerformDeferredCacheUpdate() { }
}
