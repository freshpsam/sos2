#include "config.h"
#include "EventTargetObservable.h"

#include "AddEventListenerOptions.h"
#include "Event.h"
#include "EventListener.h"
#include "EventTarget.h"
#include "EventTargetInlines.h"
#include "JSDOMGlobalObject.h"
#include "JSEvent.h"
#include "Observable.h"
#include "ObservableEventListenerOptions.h"
#include "ScriptExecutionContext.h"
#include "Subscriber.h"
#include "SubscriberCallback.h"
#include <JavaScriptCore/JSCJSValueInlines.h>
#include <JavaScriptCore/JSLock.h>

namespace WebCore {

class ObservableEventListener final : public EventListener {
public:
    static Ref<ObservableEventListener> create(Subscriber& subscriber)
    {
        return adoptRef(*new ObservableEventListener(subscriber));
    }

private:
    explicit ObservableEventListener(Subscriber& subscriber)
        : EventListener(CPPEventListenerType)
        , m_subscriber(subscriber)
    {
    }

    void handleEvent(ScriptExecutionContext& context, Event& event) final
    {
        auto* globalObject = downcast<JSDOMGlobalObject>(context.globalObject());
        if (!globalObject)
            return;
        JSC::JSLockHolder lock(globalObject->vm());
        protect(m_subscriber)->next(toJS(globalObject, globalObject, event));
    }

    const Ref<Subscriber> m_subscriber;
};

Ref<Observable> EventTargetObservable::when(EventTarget& target, ScriptExecutionContext& context, const AtomString& type, const ObservableEventListenerOptions& options)
{
    return Observable::create(createSubscriberCallback(context, [target = WeakPtr<EventTarget, WeakPtrImplWithEventTargetData> { target }, type, options](ScriptExecutionContext&, Subscriber& subscriber) {
        RefPtr protectedTarget = target.get();
        if (!protectedTarget || subscriber.signal().aborted())
            return;

        // The subscription's signal removes the listener.
        AddEventListenerOptions listenerOptions;
        listenerOptions.capture = options.capture;
        listenerOptions.passive = options.passive;
        listenerOptions.signal = &subscriber.signal();
        protectedTarget->addEventListener(type, ObservableEventListener::create(subscriber), listenerOptions);
    }));
}

} // namespace WebCore
