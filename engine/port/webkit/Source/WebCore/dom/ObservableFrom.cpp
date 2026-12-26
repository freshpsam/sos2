#include "config.h"
#include "ObservableFrom.h"

#include "AbortSignal.h"
#include "ContextDestructionObserverInlines.h"
#include "JSDOMExceptionHandling.h"
#include "JSDOMGlobalObject.h"
#include "JSDOMGuardedObject.h"
#include "JSDOMPromise.h"
#include "JSObservable.h"
#include "Observable.h"
#include "ScriptExecutionContext.h"
#include "Subscriber.h"
#include "SubscriberCallback.h"
#include <JavaScriptCore/Error.h>
#include <JavaScriptCore/Exception.h>
#include <JavaScriptCore/IteratorOperations.h>
#include <JavaScriptCore/JSCJSValueInlines.h>
#include <JavaScriptCore/JSObjectInlines.h>
#include <JavaScriptCore/JSPromise.h>
#include <JavaScriptCore/TopExceptionScope.h>

namespace WebCore {

class NativeSubscriberCallback final : public SubscriberCallback {
public:
    NativeSubscriberCallback(ScriptExecutionContext& context, Function<void(ScriptExecutionContext&, Subscriber&)>&& subscribe)
        : SubscriberCallback(&context)
        , m_subscribe(WTF::move(subscribe))
    {
    }

    CallbackResult<void> invoke(Subscriber& subscriber) final
    {
        if (RefPtr context = scriptExecutionContext())
            m_subscribe(*context, subscriber);
        else
            subscriber.complete();
        return { };
    }

    CallbackResult<void> invokeRethrowingException(Subscriber& subscriber) final
    {
        return invoke(subscriber);
    }

private:
    bool hasCallback() const final { return true; }

    const Function<void(ScriptExecutionContext&, Subscriber&)> m_subscribe;
};

Ref<SubscriberCallback> createSubscriberCallback(ScriptExecutionContext& context, Function<void(ScriptExecutionContext&, Subscriber&)>&& subscribe)
{
    return adoptRef(*new NativeSubscriberCallback(context, WTF::move(subscribe)));
}

// Keeps a JS object of an Observable or of a running conversion alive.
class ObservableFromValue final : public DOMGuarded<JSC::JSObject> {
public:
    static Ref<ObservableFromValue> create(JSDOMGlobalObject& globalObject, JSC::JSObject& object) { return adoptRef(*new ObservableFromValue(globalObject, object)); }

    JSC::JSObject* object() const { return guarded(); }

private:
    ObservableFromValue(JSDOMGlobalObject& globalObject, JSC::JSObject& object)
        : DOMGuarded<JSC::JSObject>(globalObject, object)
    {
    }
};

// A synchronous iteration, closed by an abort while it runs.
class ObservableSyncIteration final : public RefCounted<ObservableSyncIteration> {
public:
    static Ref<ObservableSyncIteration> create(JSDOMGlobalObject& globalObject, JSC::JSValue iterator) { return adoptRef(*new ObservableSyncIteration(globalObject, iterator)); }

    void finish() { m_finished = true; }

    // IteratorClose; its errors propagate to the caller of abort(). Not
    // JSC::iteratorClose(), whose error names neither return() nor Object.
    void close()
    {
        if (m_finished)
            return;
        m_finished = true;

        Ref vm = m_globalObject->vm();
        JSC::JSLockHolder lock(vm);
        auto scope = DECLARE_THROW_SCOPE(vm);

        auto* iterator = m_iterator.getObject();
        if (!iterator)
            return;
        JSC::CallData callData;
        auto returnMethod = iterator->getMethod(m_globalObject, callData, vm->propertyNames->returnKeyword, "The iterator's return() is not a function"_s);
        RETURN_IF_EXCEPTION(scope, void());
        if (returnMethod.isUndefined())
            return;

        JSC::MarkedArgumentBuffer arguments;
        auto result = JSC::call(m_globalObject, returnMethod, callData, iterator, arguments);
        RETURN_IF_EXCEPTION(scope, void());
        if (!result.isObject())
            JSC::throwTypeError(m_globalObject, scope, "The iterator's return() must return an Object"_s);
    }

private:
    ObservableSyncIteration(JSDOMGlobalObject& globalObject, JSC::JSValue iterator)
        : m_globalObject(&globalObject)
        , m_iterator(iterator)
    {
    }

    // Only used while the iteration runs, when the caller's stack holds them.
    JSDOMGlobalObject* m_globalObject;
    JSC::JSValue m_iterator;
    bool m_finished { false };
};

// https://wicg.github.io/observable/#from-iterable-conversion
static void subscribeToIterable(ObservableFromValue& iterableValue, Subscriber& subscriber)
{
    auto* globalObject = iterableValue.globalObject();
    auto* iterable = iterableValue.object();
    if (!globalObject || !iterable || subscriber.signal().aborted())
        return;

    Ref vm = globalObject->vm();
    JSC::JSLockHolder lock(vm);
    auto scope = DECLARE_TOP_EXCEPTION_SCOPE(vm);

    auto iteratorRecord = JSC::iteratorForIterable(globalObject, iterable);
    if (auto* exception = scope.exception()) {
        scope.clearException();
        subscriber.error(exception->value());
        return;
    }
    if (subscriber.signal().aborted())
        return;

    JSC::EnsureStillAliveScope keepIteratorAlive(iteratorRecord.iterator);
    JSC::EnsureStillAliveScope keepNextMethodAlive(iteratorRecord.nextMethod);

    Ref iteration = ObservableSyncIteration::create(*globalObject, iteratorRecord.iterator);
    subscriber.signal().addAlgorithm([iteration](JSC::JSValue) {
        iteration->close();
    });

    while (true) {
        auto result = JSC::iteratorStep(globalObject, iteratorRecord);
        JSC::JSValue value;
        if (!scope.exception() && !result.isFalse())
            value = JSC::iteratorValue(globalObject, result);
        if (auto* exception = scope.exception()) {
            scope.clearException();
            iteration->finish();
            subscriber.error(exception->value());
            break;
        }
        if (result.isFalse()) {
            iteration->finish();
            subscriber.complete();
            break;
        }

        subscriber.next(value);
        // An error from return() during an abort stays pending for the subscriber.
        if (scope.exception() || subscriber.signal().aborted())
            break;
    }

    iteration->finish();
}

// An asynchronous iteration: each step waits for the promise of next().
class ObservableAsyncIteration final : public RefCounted<ObservableAsyncIteration> {
public:
    static Ref<ObservableAsyncIteration> create(Subscriber& subscriber, Ref<ObservableFromValue>&& iterator) { return adoptRef(*new ObservableAsyncIteration(subscriber, WTF::move(iterator))); }

    void setNextMethod(JSDOMGlobalObject& globalObject, JSC::JSValue nextMethod)
    {
        m_hasNextMethod = true;
        if (auto* object = nextMethod.getObject())
            m_nextMethod = ObservableFromValue::create(globalObject, *object);
    }

    void step()
    {
        Ref subscriber = m_subscriber;
        auto* globalObject = m_iterator->globalObject();
        auto* iterator = m_iterator->object();
        if (subscriber->signal().aborted() || !globalObject || !iterator)
            return;

        Ref vm = globalObject->vm();
        JSC::JSLockHolder lock(vm);
        auto scope = DECLARE_TOP_EXCEPTION_SCOPE(vm);

        // The result is always wrapped in a promise, so errors arrive in a microtask.
        JSC::JSPromise* promise = nullptr;
        auto result = callNext(*globalObject, *iterator);
        if (!scope.exception())
            promise = JSC::JSPromise::resolvedPromise(globalObject, result);
        if (auto* exception = scope.exception()) {
            scope.clearException();
            promise = JSC::JSPromise::rejectedPromise(globalObject, exception->value());
        }
        if (!promise)
            return;

        DOMPromise::whenPromiseIsSettled(globalObject, promise, [protectedThis = Ref { *this }](JSDOMGlobalObject* globalObject, bool isFulfilled, JSC::JSValue result) {
            protectedThis->settled(globalObject, isFulfilled, result);
        });
    }

    // AsyncIteratorClose; its failures become unhandled rejections.
    void close(JSC::JSValue reason)
    {
        if (m_finished)
            return;
        m_finished = true;

        auto* globalObject = m_iterator->globalObject();
        auto* iterator = m_iterator->object();
        if (!globalObject || !iterator)
            return;

        Ref vm = globalObject->vm();
        JSC::JSLockHolder lock(vm);
        auto scope = DECLARE_TOP_EXCEPTION_SCOPE(vm);

        JSC::JSPromise* promise = nullptr;
        JSC::CallData callData;
        auto returnMethod = iterator->getMethod(globalObject, callData, vm->propertyNames->returnKeyword, "The iterator's return() is not a function"_s);
        if (!scope.exception()) {
            if (returnMethod.isUndefined())
                return;
            JSC::MarkedArgumentBuffer arguments;
            arguments.append(reason);
            auto result = JSC::call(globalObject, returnMethod, callData, iterator, arguments);
            if (!scope.exception())
                promise = JSC::JSPromise::resolvedPromise(globalObject, result);
        }
        if (auto* exception = scope.exception()) {
            scope.clearException();
            JSC::JSPromise::rejectedPromise(globalObject, exception->value());
            return;
        }
        if (!promise)
            return;

        DOMPromise::whenPromiseIsSettled(globalObject, promise, [](JSDOMGlobalObject* globalObject, bool isFulfilled, JSC::JSValue result) {
            if (!globalObject)
                return;
            if (!isFulfilled)
                JSC::JSPromise::rejectedPromise(globalObject, result);
            else if (!result.isObject())
                JSC::JSPromise::rejectedPromise(globalObject, JSC::createTypeError(globalObject, "The iterator's return() must return an Object"_s));
        });
    }

private:
    ObservableAsyncIteration(Subscriber& subscriber, Ref<ObservableFromValue>&& iterator)
        : m_subscriber(subscriber)
        , m_iterator(WTF::move(iterator))
    {
    }

    JSC::JSValue callNext(JSDOMGlobalObject& globalObject, JSC::JSObject& iterator)
    {
        Ref vm = globalObject.vm();
        auto scope = DECLARE_THROW_SCOPE(vm);

        // next is read at the first step, not when the iterator is obtained.
        if (!m_hasNextMethod) {
            auto nextMethod = iterator.get(&globalObject, vm->propertyNames->next);
            RETURN_IF_EXCEPTION(scope, { });
            setNextMethod(globalObject, nextMethod);
        }

        auto* nextMethod = m_nextMethod ? m_nextMethod->object() : nullptr;
        auto callData = nextMethod ? JSC::getCallData(nextMethod) : JSC::CallData { };
        if (callData.type == JSC::CallData::Type::None) {
            JSC::throwTypeError(&globalObject, scope, "The iterator's next() is not a function"_s);
            return { };
        }

        JSC::MarkedArgumentBuffer arguments;
        RELEASE_AND_RETURN(scope, JSC::call(&globalObject, nextMethod, callData, &iterator, arguments));
    }

    void settled(JSDOMGlobalObject* globalObject, bool isFulfilled, JSC::JSValue result)
    {
        Ref subscriber = m_subscriber;
        if (!isFulfilled) {
            m_finished = true;
            subscriber->error(result);
            return;
        }
        if (!globalObject)
            return;

        Ref vm = globalObject->vm();
        JSC::JSLockHolder lock(vm);
        auto scope = DECLARE_TOP_EXCEPTION_SCOPE(vm);

        // The result is examined even after an abort; only further steps stop.
        if (!result.isObject()) {
            m_finished = true;
            subscriber->error(JSC::createTypeError(globalObject, "The iterator result is not an object"_s));
            return;
        }

        bool done = JSC::iteratorCompleteExported(globalObject, result);
        JSC::JSValue value;
        if (!scope.exception() && !done)
            value = JSC::iteratorValue(globalObject, result);
        if (auto* exception = scope.exception()) {
            scope.clearException();
            m_finished = true;
            subscriber->error(exception->value());
            return;
        }
        if (done) {
            m_finished = true;
            subscriber->complete();
            return;
        }

        subscriber->next(value);
        if (auto* exception = scope.exception()) {
            scope.clearException();
            reportException(globalObject, exception);
        }
        step();
    }

    const Ref<Subscriber> m_subscriber;
    const Ref<ObservableFromValue> m_iterator;
    RefPtr<ObservableFromValue> m_nextMethod;
    bool m_hasNextMethod { false };
    bool m_finished { false };
};

// GetIterator(async), falling back to the sync iterator, whose values are not awaited.
static JSC::IterationRecord getAsyncIterator(JSDOMGlobalObject& globalObject, JSC::JSObject& iterable, bool& hasNextMethod)
{
    Ref vm = globalObject.vm();
    auto scope = DECLARE_THROW_SCOPE(vm);

    JSC::CallData callData;
    auto method = iterable.getMethod(&globalObject, callData, vm->propertyNames->asyncIteratorSymbol, "Symbol.asyncIterator is not a function"_s);
    RETURN_IF_EXCEPTION(scope, { });

    if (method.isUndefined()) {
        hasNextMethod = true;
        RELEASE_AND_RETURN(scope, JSC::iteratorForIterable(&globalObject, &iterable));
    }

    JSC::MarkedArgumentBuffer arguments;
    auto iterator = JSC::call(&globalObject, method, callData, &iterable, arguments);
    RETURN_IF_EXCEPTION(scope, { });
    if (!iterator.isObject()) {
        JSC::throwTypeError(&globalObject, scope, "Symbol.asyncIterator() must return an object"_s);
        return { };
    }
    return { iterator, { } };
}

// https://wicg.github.io/observable/#from-async-iterable-conversion
static void subscribeToAsyncIterable(ObservableFromValue& iterableValue, Subscriber& subscriber)
{
    auto* globalObject = iterableValue.globalObject();
    auto* iterable = iterableValue.object();
    if (!globalObject || !iterable || subscriber.signal().aborted())
        return;

    Ref vm = globalObject->vm();
    JSC::JSLockHolder lock(vm);
    auto scope = DECLARE_TOP_EXCEPTION_SCOPE(vm);

    bool hasNextMethod = false;
    auto iteratorRecord = getAsyncIterator(*globalObject, *iterable, hasNextMethod);
    if (auto* exception = scope.exception()) {
        scope.clearException();
        subscriber.error(exception->value());
        return;
    }
    if (subscriber.signal().aborted())
        return;

    Ref iteration = ObservableAsyncIteration::create(subscriber, ObservableFromValue::create(*globalObject, *iteratorRecord.iterator.getObject()));
    if (hasNextMethod)
        iteration->setNextMethod(*globalObject, iteratorRecord.nextMethod);
    subscriber.signal().addAlgorithm([iteration](JSC::JSValue reason) {
        iteration->close(reason);
    });
    iteration->step();
}

// https://wicg.github.io/observable/#from-promise-conversion
static void subscribeToPromise(ObservableFromValue& promiseValue, Subscriber& subscriber)
{
    auto* globalObject = promiseValue.globalObject();
    auto* promise = dynamicDowncast<JSC::JSPromise>(promiseValue.object());
    if (!globalObject || !promise)
        return;

    DOMPromise::whenPromiseIsSettled(globalObject, promise, [subscriber = Ref { subscriber }](JSDOMGlobalObject*, bool isFulfilled, JSC::JSValue result) {
        if (!isFulfilled) {
            subscriber->error(result);
            return;
        }
        subscriber->next(result);
        subscriber->complete();
    });
}

// An Observable that subscribes by one of the conversions above, keeping the converted object alive.
static Ref<Observable> observableFrom(ScriptExecutionContext& context, JSDOMGlobalObject& globalObject, JSC::JSObject& object, void (*subscribe)(ObservableFromValue&, Subscriber&))
{
    return Observable::create(createSubscriberCallback(context, [value = ObservableFromValue::create(globalObject, object), subscribe](ScriptExecutionContext&, Subscriber& subscriber) {
        subscribe(value.get(), subscriber);
    }));
}

// https://wicg.github.io/observable/#convert-to-an-observable
// Converts an Observable, async iterable, iterable or promise. Returns null
// with a JS exception pending for anything else.
static RefPtr<Observable> convertToObservable(ScriptExecutionContext& context, JSDOMGlobalObject& globalObject, JSC::JSValue value)
{
    Ref vm = globalObject.vm();
    auto scope = DECLARE_THROW_SCOPE(vm);

    auto* object = value.getObject();
    if (!object) {
        JSC::throwTypeError(&globalObject, scope, "Only objects convert to an Observable"_s);
        return nullptr;
    }

    if (RefPtr observable = JSObservable::toWrapped(vm, object))
        return observable;

    JSC::CallData callData;
    auto asyncIteratorMethod = object->getMethod(&globalObject, callData, vm->propertyNames->asyncIteratorSymbol, "Symbol.asyncIterator is not a function"_s);
    RETURN_IF_EXCEPTION(scope, nullptr);
    if (!asyncIteratorMethod.isUndefined())
        return observableFrom(context, globalObject, *object, subscribeToAsyncIterable);

    auto iteratorMethod = object->getMethod(&globalObject, callData, vm->propertyNames->iteratorSymbol, "Symbol.iterator is not a function"_s);
    RETURN_IF_EXCEPTION(scope, nullptr);
    if (!iteratorMethod.isUndefined())
        return observableFrom(context, globalObject, *object, subscribeToIterable);

    if (object->inherits<JSC::JSPromise>())
        return observableFrom(context, globalObject, *object, subscribeToPromise);

    JSC::throwTypeError(&globalObject, scope, "The value is not an Observable, an iterable or a Promise"_s);
    return nullptr;
}

ExceptionOr<Ref<Observable>> Observable::from(ScriptExecutionContext& context, JSC::JSValue value)
{
    auto* globalObject = downcast<JSDOMGlobalObject>(context.globalObject());
    if (!globalObject)
        return Exception { ExceptionCode::InvalidStateError };

    RefPtr observable = convertToObservable(context, *globalObject, value);
    if (!observable)
        return Exception { ExceptionCode::ExistingExceptionError };
    return observable.releaseNonNull();
}

RefPtr<Observable> observableFromCallback(ScriptExecutionContext& context, Subscriber& subscriber, NOESCAPE const Function<CallbackResult<JSC::JSValue>()>& callback)
{
    auto* globalObject = downcast<JSDOMGlobalObject>(context.globalObject());
    if (!globalObject)
        return nullptr;

    Ref vm = globalObject->vm();
    JSC::JSLockHolder lock(vm);
    auto scope = DECLARE_TOP_EXCEPTION_SCOPE(vm);

    auto result = callback();
    RefPtr<Observable> observable;
    if (!scope.exception() && result.type() == CallbackResultType::Success)
        observable = convertToObservable(context, *globalObject, result.releaseReturnValue());
    if (auto* exception = scope.exception()) {
        scope.clearException();
        subscriber.error(exception->value());
        return nullptr;
    }
    return observable;
}

} // namespace WebCore
