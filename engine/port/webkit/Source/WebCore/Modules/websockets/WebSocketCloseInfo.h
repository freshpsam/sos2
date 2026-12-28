#pragma once

#include <optional>
#include <wtf/text/WTFString.h>

namespace WebCore {

struct WebSocketCloseInfo {
    std::optional<uint16_t> closeCode;
    String reason;
};

} // namespace WebCore
