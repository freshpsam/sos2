#pragma once

#include "CallbackResult.h"
#include <wtf/Forward.h>

namespace JSC {
class JSValue;
}

namespace WebCore {

class Observable;
class ScriptExecutionContext;
class Subscriber;

// Observable::from() of what a callback returns (flatMap()'s and switchMap()'s mapper, catch()'s callback).
// Null when the callback cannot run, or when it or the conversion throws: the subscriber then errors.
RefPtr<Observable> observableFromCallback(ScriptExecutionContext&, Subscriber&, NOESCAPE const Function<CallbackResult<JSC::JSValue>()>&);

} // namespace WebCore
