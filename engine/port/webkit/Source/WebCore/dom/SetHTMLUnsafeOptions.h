#pragma once

#include "SanitizerConfig.h"

namespace WebCore {

struct SetHTMLUnsafeOptions {
    std::optional<Variant<SanitizerConfig, String>> sanitizer;
    bool runScripts { false };
};

} // namespace WebCore
