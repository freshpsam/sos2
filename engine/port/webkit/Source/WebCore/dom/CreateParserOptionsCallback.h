#pragma once

#include "ActiveDOMCallback.h"
#include "CallbackResult.h"
#include "SetHTMLUnsafeOptions.h"
#include <JavaScriptCore/Strong.h>
#include <wtf/RefCounted.h>

namespace WebCore {

class CreateParserOptionsCallback : public ThreadSafeRefCounted<CreateParserOptionsCallback>, public ActiveDOMCallback {
public:
    using ActiveDOMCallback::ActiveDOMCallback;

    // ContextDestructionObserver.
    void ref() const final { ThreadSafeRefCounted::ref(); }
    void deref() const final { ThreadSafeRefCounted::deref(); }

    virtual bool hasCallback() const = 0;
    virtual bool isJSCreateParserOptionsCallback() const { return false; }

    virtual CallbackResult<std::optional<SetHTMLUnsafeOptions>> invoke(const SetHTMLUnsafeOptions&, FixedVector<JSC::Strong<JSC::Unknown>>&& arguments) = 0;
    virtual CallbackResult<std::optional<SetHTMLUnsafeOptions>> invokeRethrowingException(const SetHTMLUnsafeOptions&, FixedVector<JSC::Strong<JSC::Unknown>>&& arguments) = 0;
};

} // namespace WebCore
