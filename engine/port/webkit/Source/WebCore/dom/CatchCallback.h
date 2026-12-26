#pragma once

#include "ActiveDOMCallback.h"
#include "CallbackResult.h"
#include <wtf/RefCounted.h>

namespace JSC {
class JSValue;
}

namespace WebCore {

class CatchCallback : public RefCounted<CatchCallback>, public ActiveDOMCallback {
public:
    using ActiveDOMCallback::ActiveDOMCallback;

    // ContextDestructionObserver.
    void ref() const final { RefCounted::ref(); }
    void deref() const final { RefCounted::deref(); }

    virtual bool isJSCatchCallback() const { return false; }

    virtual CallbackResult<JSC::JSValue> invoke(JSC::JSValue) = 0;
    virtual CallbackResult<JSC::JSValue> invokeRethrowingException(JSC::JSValue) = 0;

private:
    virtual bool hasCallback() const = 0;
};

} // namespace WebCore
