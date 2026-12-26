#pragma once

#include <optional>

namespace WebCore {

struct ObservableEventListenerOptions {
    bool capture { false };
    std::optional<bool> passive;
};

} // namespace WebCore
