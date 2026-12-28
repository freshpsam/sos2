#include "config.h"
#include "Observable.h"

#include "AbortController.h"
#include "AbortSignal.h"
#include "CatchCallback.h"
#include "ContextDestructionObserverInlines.h"
#include "InternalObserver.h"
#include "JSDOMConvertAny.h"
#include "JSDOMGlobalObject.h"
#include "JSDOMPromiseDeferred.h"
#include "JSValueInWrappedObjectInlines.h"
#include "MapperCallback.h"
#include "ObservableFrom.h"
#include "ScriptExecutionContext.h"
#include "ScriptWrappableInlines.h"
#include "SubscribeOptions.h"
#include "Subscriber.h"
#include "SubscriberCallback.h"
#include "VoidCallback.h"
#include <JavaScriptCore/JSArray.h>
#include <JavaScriptCore/JSCJSValueInlines.h>
#include <JavaScriptCore/JSGlobalObjectInlines.h>
#include <JavaScriptCore/JSObjectInlines.h>
#include <JavaScriptCore/TopExceptionScope.h>

// The operators WebKit's Observable lacks: https://wicg.github.io/observable/#operators
namespace WebCore {

namespace {

template<typename Observer, typename... Arguments>
Ref<Observer> createObserver(ScriptExecutionContext& context, Arguments&&... arguments)
{
    Ref observer = adoptRef(*new Observer(context, std::forward<Arguments>(arguments)...));
    observer->suspendIfNeeded();
    return observer;
}

// Puts value at index of the JS array that array holds, or gets with its first value.
bool putInArray(const InternalObserver& observer, JSValueInWrappedObject& array, unsigned index, JSC::JSValue value)
{
    RefPtr context = observer.scriptExecutionContext();
    auto* globalObject = context ? context->globalObject() : nullptr;
    if (!globalObject)
        return false;

    Ref vm = globalObject->vm();
    JSC::JSLockHolder lock(vm);
    auto scope = DECLARE_TOP_EXCEPTION_SCOPE(vm);

    auto* values = dynamicDowncast<JSC::JSArray>(array.getValue());
    if (!values) {
        values = JSC::constructEmptyArray(globalObject, static_cast<JSC::ArrayAllocationProfile*>(nullptr));
        if (!values) {
            scope.clearException();
            return false;
        }
        auto* owner = observer.subscriber() ? observer.subscriber()->wrapper() : nullptr;
        array.set(*globalObject, owner, values);
    }
    values->putDirectIndex(globalObject, index, value);
    scope.clearException();
    return true;
}

// Passes next(), error() and complete() on to a subscriber, whose wrapper marks its observers.
class ForwardingObserver : public InternalObserver {
public:
    ForwardingObserver(ScriptExecutionContext& context, Subscriber& subscriber)
        : InternalObserver(context)
        , m_subscriber(subscriber)
    {
    }

    void next(JSC::JSValue value) override { protect(m_subscriber)->next(value); }
    void error(JSC::JSValue value) override { protect(m_subscriber)->error(value); }

    void complete() override
    {
        InternalObserver::complete();
        protect(m_subscriber)->complete();
    }

    void visitAdditionalChildrenInGCThread(JSC::AbstractSlotVisitor&) const override { }

protected:
    const Ref<Subscriber> m_subscriber;
};

// The notifier's first value or error completes the result, its completion does nothing.
class NotifierObserver final : public ForwardingObserver {
public:
    using ForwardingObserver::ForwardingObserver;

    void next(JSC::JSValue) final { protect(m_subscriber)->complete(); }
    void error(JSC::JSValue) final { protect(m_subscriber)->complete(); }
    void complete() final { InternalObserver::complete(); }
};

// The source's error is replaced by the Observable the callback returns.
class CatchObserver final : public ForwardingObserver {
public:
    CatchObserver(ScriptExecutionContext& context, Subscriber& subscriber, CatchCallback& callback)
        : ForwardingObserver(context, subscriber)
        , m_callback(callback)
    {
    }

    void error(JSC::JSValue value) final
    {
        RefPtr context = scriptExecutionContext();
        if (!context)
            return;

        Ref subscriber = m_subscriber;
        RefPtr innerObservable = observableFromCallback(*context, subscriber, [&] {
            return protect(m_callback)->invokeRethrowingException(value);
        });
        if (innerObservable)
            innerObservable->subscribeInternal(*context, createObserver<ForwardingObserver>(*context, subscriber), SubscribeOptions { &subscriber->signal() });
    }

    void visitAdditionalChildrenInGCThread(JSC::AbstractSlotVisitor& visitor) const final
    {
        m_callback->visitJSFunctionInGCThread(visitor);
    }

private:
    const Ref<CatchCallback> m_callback;
};

// Observes the source of flatMap() or switchMap(), whose mapper makes an inner Observable of a value.
class MappingObserver : public ForwardingObserver {
public:
    MappingObserver(ScriptExecutionContext& context, Subscriber& subscriber, MapperCallback& mapper)
        : ForwardingObserver(context, subscriber)
        , m_mapper(mapper)
    {
    }

    virtual void innerComplete() = 0;

    void visitAdditionalChildrenInGCThread(JSC::AbstractSlotVisitor& visitor) const override
    {
        m_mapper->visitJSFunctionInGCThread(visitor);
    }

protected:
    const Ref<MapperCallback> m_mapper;
    uint64_t m_index { 0 };
    bool m_sourceHasCompleted { false };
};

// Observes an inner Observable: its values and errors go to the result, its completion to the
// source's observer, whose state it keeps marked once the source is done.
class InnerObserver final : public ForwardingObserver {
public:
    InnerObserver(ScriptExecutionContext& context, Subscriber& subscriber, MappingObserver& outer)
        : ForwardingObserver(context, subscriber)
        , m_outer(outer)
    {
    }

    void complete() final
    {
        InternalObserver::complete();
        protect(m_outer)->innerComplete();
    }

    void visitAdditionalChildrenInGCThread(JSC::AbstractSlotVisitor& visitor) const final
    {
        m_outer->visitAdditionalChildrenInGCThread(visitor);
    }

private:
    const Ref<MappingObserver> m_outer;
};

// Values wait in a queue while an inner Observable runs.
class FlatMapObserver final : public MappingObserver {
public:
    using MappingObserver::MappingObserver;

    void next(JSC::JSValue value) final
    {
        if (m_hasActiveInnerSubscription) {
            if (putInArray(*this, m_queue, m_queueEnd, value))
                ++m_queueEnd;
            return;
        }
        m_hasActiveInnerSubscription = true;
        processValue(value);
    }

    void complete() final
    {
        InternalObserver::complete();
        m_sourceHasCompleted = true;
        if (!m_hasActiveInnerSubscription && m_queueStart == m_queueEnd)
            protect(m_subscriber)->complete();
    }

    void innerComplete() final
    {
        if (m_queueStart != m_queueEnd) {
            processValue(dequeue());
            return;
        }
        m_hasActiveInnerSubscription = false;
        if (m_sourceHasCompleted)
            protect(m_subscriber)->complete();
    }

    void visitAdditionalChildrenInGCThread(JSC::AbstractSlotVisitor& visitor) const final
    {
        MappingObserver::visitAdditionalChildrenInGCThread(visitor);
        m_queue.visitInGCThread(visitor);
    }

private:
    JSC::JSValue dequeue()
    {
        RefPtr context = scriptExecutionContext();
        auto* globalObject = context ? context->globalObject() : nullptr;
        auto* queue = dynamicDowncast<JSC::JSArray>(m_queue.getValue());
        if (!globalObject || !queue) {
            m_queueStart = m_queueEnd = 0;
            return JSC::jsUndefined();
        }

        Ref vm = globalObject->vm();
        JSC::JSLockHolder lock(vm);
        auto scope = DECLARE_TOP_EXCEPTION_SCOPE(vm);

        auto value = queue->getIndex(globalObject, m_queueStart);
        queue->putDirectIndex(globalObject, m_queueStart, JSC::jsUndefined());
        scope.clearException();
        if (++m_queueStart == m_queueEnd)
            m_queueStart = m_queueEnd = 0;
        return value;
    }

    void processValue(JSC::JSValue value)
    {
        RefPtr context = scriptExecutionContext();
        if (!context)
            return;

        Ref subscriber = m_subscriber;
        RefPtr innerObservable = observableFromCallback(*context, subscriber, [&] {
            return protect(m_mapper)->invokeRethrowingException(value, m_index++);
        });
        if (innerObservable)
            innerObservable->subscribeInternal(*context, createObserver<InnerObserver>(*context, subscriber, *this), SubscribeOptions { &subscriber->signal() });
    }

    JSValueInWrappedObject m_queue;
    unsigned m_queueStart { 0 };
    unsigned m_queueEnd { 0 };
    bool m_hasActiveInnerSubscription { false };
};

// Each value aborts the running inner Observable and starts a new one.
class SwitchMapObserver final : public MappingObserver {
public:
    using MappingObserver::MappingObserver;

    void next(JSC::JSValue value) final
    {
        RefPtr context = scriptExecutionContext();
        if (!context)
            return;

        Ref subscriber = m_subscriber;
        RefPtr<AbortController> controller;
        RefPtr innerObservable = observableFromCallback(*context, subscriber, [&] {
            if (RefPtr previousController = std::exchange(m_activeInnerAbortController, nullptr))
                previousController->abort(JSC::jsUndefined());
            controller = AbortController::create(*context);
            m_activeInnerAbortController = controller;
            return protect(m_mapper)->invokeRethrowingException(value, m_index++);
        });
        if (!innerObservable)
            return;

        // The inner subscription ends with the result's or with the next value's.
        Vector<Ref<AbortSignal>> signals { Ref { controller->signal() }, Ref { subscriber->signal() } };
        Ref innerSignal = AbortSignal::any(*context, signals);
        innerObservable->subscribeInternal(*context, createObserver<InnerObserver>(*context, subscriber, *this), SubscribeOptions { WTF::move(innerSignal) });
    }

    void complete() final
    {
        InternalObserver::complete();
        m_sourceHasCompleted = true;
        if (!m_activeInnerAbortController)
            protect(m_subscriber)->complete();
    }

    void innerComplete() final
    {
        if (m_sourceHasCompleted) {
            protect(m_subscriber)->complete();
            return;
        }
        m_activeInnerAbortController = nullptr;
    }

private:
    RefPtr<AbortController> m_activeInnerAbortController;
};

class ToArrayObserver final : public InternalObserver {
public:
    ToArrayObserver(ScriptExecutionContext& context, Ref<DeferredPromise>&& promise)
        : InternalObserver(context)
        , m_promise(WTF::move(promise))
    {
    }

    void next(JSC::JSValue value) final
    {
        if (putInArray(*this, m_values, m_count, value))
            ++m_count;
    }

    void error(JSC::JSValue value) final { protect(m_promise)->reject<IDLAny>(value); }

    void complete() final
    {
        InternalObserver::complete();

        JSC::JSValue values = m_values.getValue(JSC::JSValue());
        if (!values) {
            RefPtr context = scriptExecutionContext();
            auto* globalObject = context ? context->globalObject() : nullptr;
            if (!globalObject)
                return;
            JSC::JSLockHolder lock(globalObject->vm());
            values = JSC::constructEmptyArray(globalObject, static_cast<JSC::ArrayAllocationProfile*>(nullptr));
            if (!values)
                return;
        }
        protect(m_promise)->resolve<IDLAny>(values);
    }

    void visitAdditionalChildrenInGCThread(JSC::AbstractSlotVisitor& visitor) const final
    {
        m_values.visitInGCThread(visitor);
    }

private:
    JSValueInWrappedObject m_values;
    unsigned m_count { 0 };
    const Ref<DeferredPromise> m_promise;
};

// Each subscription to the result observes the source with an Observer that runs callback.
template<typename Observer, typename Callback>
Ref<Observable> observableWithCallback(ScriptExecutionContext& context, Observable& source, Callback& callback)
{
    return Observable::create(createSubscriberCallback(context, [source = Ref { source }, callback = Ref { callback }](ScriptExecutionContext& context, Subscriber& subscriber) {
        source->subscribeInternal(context, createObserver<Observer>(context, subscriber, callback.get()), SubscribeOptions { &subscriber.signal() });
    }));
}

} // namespace

ExceptionOr<Ref<Observable>> Observable::takeUntil(ScriptExecutionContext& context, JSC::JSValue value)
{
    auto notifier = from(context, value);
    if (notifier.hasException())
        return notifier.releaseException();
    return create(createSubscriberCallback(context, [source = Ref { *this }, notifier = notifier.releaseReturnValue()](ScriptExecutionContext& context, Subscriber& subscriber) {
        notifier->subscribeInternal(context, createObserver<NotifierObserver>(context, subscriber), SubscribeOptions { &subscriber.signal() });
        if (subscriber.active())
            source->subscribeInternal(context, createObserver<ForwardingObserver>(context, subscriber), SubscribeOptions { &subscriber.signal() });
    }));
}

Ref<Observable> Observable::flatMap(ScriptExecutionContext& context, MapperCallback& mapper)
{
    return observableWithCallback<FlatMapObserver>(context, *this, mapper);
}

Ref<Observable> Observable::switchMap(ScriptExecutionContext& context, MapperCallback& mapper)
{
    return observableWithCallback<SwitchMapObserver>(context, *this, mapper);
}

Ref<Observable> Observable::catchFunction(ScriptExecutionContext& context, CatchCallback& callback)
{
    return observableWithCallback<CatchObserver>(context, *this, callback);
}

// The callback runs as a teardown of the result's subscription.
Ref<Observable> Observable::finally(ScriptExecutionContext& context, Ref<VoidCallback>&& callback)
{
    return create(createSubscriberCallback(context, [source = Ref { *this }, callback = WTF::move(callback)](ScriptExecutionContext& context, Subscriber& subscriber) {
        subscriber.addTeardown(callback);
        source->subscribeInternal(context, createObserver<ForwardingObserver>(context, subscriber), SubscribeOptions { &subscriber.signal() });
    }));
}

void Observable::toArray(ScriptExecutionContext& context, SubscribeOptions&& options, Ref<DeferredPromise>&& promise)
{
    if (RefPtr signal = options.signal) {
        if (signal->aborted())
            return promise->reject<IDLAny>(signal->reason().getValue());

        signal->addAlgorithm([promise](JSC::JSValue reason) {
            promise->reject<IDLAny>(reason);
        });
    }
    subscribeInternal(context, createObserver<ToArrayObserver>(context, WTF::move(promise)), WTF::move(options));
}

} // namespace WebCore
