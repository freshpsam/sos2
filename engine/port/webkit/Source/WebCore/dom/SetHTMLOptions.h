#pragma once

#include "SanitizerConfig.h"

namespace WebCore {

struct SetHTMLOptions {
    std::optional<Variant<SanitizerConfig, String>> sanitizer;
};

} // namespace WebCore
