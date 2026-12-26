#include "config.h"
#include "WebSocketError.h"

#include "ExceptionOr.h"
#include "WebSocketCloseInfo.h"
#include <wtf/text/CString.h>

namespace WebCore {

ExceptionOr<Ref<WebSocketError>> WebSocketError::create(String&& message, WebSocketCloseInfo&& init)
{
    auto result = validate(init);
    if (result.hasException())
        return result.releaseException();
    return create(WTF::move(message), init.closeCode, init.reason);
}

Ref<WebSocketError> WebSocketError::create(String&& message, std::optional<uint16_t> closeCode, const String& reason)
{
    return adoptRef(*new WebSocketError(WTF::move(message), closeCode, reason));
}

WebSocketError::WebSocketError(String&& message, std::optional<uint16_t> closeCode, const String& reason)
    : DOMException(0, "WebSocketError"_s, WTF::move(message), DOMException::Type::WebSocketError)
    , m_closeCode(closeCode)
    , m_reason(reason.isNull() ? emptyString() : reason)
{
}

// https://websockets.spec.whatwg.org/#validate-close-code-and-reason
ExceptionOr<void> WebSocketError::validate(WebSocketCloseInfo& info)
{
    if (info.closeCode && *info.closeCode != 1000 && (*info.closeCode < 3000 || *info.closeCode > 4999))
        return Exception { ExceptionCode::InvalidAccessError, "The close code must be 1000 or between 3000 and 4999."_s };
    if (info.reason.utf8(StrictConversionReplacingUnpairedSurrogatesWithFFFD).length() > 123)
        return Exception { ExceptionCode::SyntaxError, "The close reason must not be longer than 123 bytes."_s };
    if (!info.closeCode && !info.reason.isEmpty())
        info.closeCode = 1000;
    return { };
}

} // namespace WebCore
