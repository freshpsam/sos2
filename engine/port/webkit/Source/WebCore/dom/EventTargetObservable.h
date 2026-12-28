#pragma once

#include <wtf/Forward.h>

namespace WebCore {

class EventTarget;
class Observable;
class ScriptExecutionContext;
struct ObservableEventListenerOptions;

// EventTarget.when(): an Observable of the events of a type.
class EventTargetObservable {
public:
    static Ref<Observable> when(EventTarget&, ScriptExecutionContext&, const AtomString& type, const ObservableEventListenerOptions&);
};

} // namespace WebCore
