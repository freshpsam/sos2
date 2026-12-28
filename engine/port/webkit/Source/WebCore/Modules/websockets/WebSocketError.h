#pragma once

#include "DOMException.h"
#include <optional>

namespace WebCore {

struct WebSocketCloseInfo;
template<typename> class ExceptionOr;

class WebSocketError final : public DOMException {
public:
    static ExceptionOr<Ref<WebSocketError>> create(String&& message, WebSocketCloseInfo&&);
    static Ref<WebSocketError> create(String&& message, std::optional<uint16_t> closeCode, const String& reason);

    // Checks a close code and reason a page gives, and defaults the code to 1000 for a reason.
    static ExceptionOr<void> validate(WebSocketCloseInfo&);

    std::optional<uint16_t> closeCode() const { return m_closeCode; }
    const String& reason() const { return m_reason; }

private:
    WebSocketError(String&& message, std::optional<uint16_t> closeCode, const String& reason);

    const std::optional<uint16_t> m_closeCode;
    const String m_reason;
};

} // namespace WebCore

SPECIALIZE_TYPE_TRAITS_BEGIN(WebCore::WebSocketError)
    static bool isType(const WebCore::DOMException& exception) { return exception.type() == WebCore::DOMException::Type::WebSocketError; }
SPECIALIZE_TYPE_TRAITS_END()
