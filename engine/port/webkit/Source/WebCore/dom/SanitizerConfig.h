#pragma once

#include <wtf/Variant.h>
#include <wtf/Vector.h>
#include <wtf/text/WTFString.h>

namespace WebCore {

struct SanitizerAttributeNamespace {
    String name;
    std::optional<String> namespaceURI;
};

using SanitizerAttribute = Variant<String, SanitizerAttributeNamespace>;

struct SanitizerElementNamespace {
    String name;
    std::optional<String> namespaceURI;
};

struct SanitizerElementNamespaceWithAttributes {
    String name;
    std::optional<String> namespaceURI;
    std::optional<Vector<SanitizerAttribute>> attributes;
    std::optional<Vector<SanitizerAttribute>> removeAttributes;
};

struct SanitizerConfig {
    std::optional<Vector<Variant<String, SanitizerElementNamespaceWithAttributes>>> elements;
    std::optional<Vector<Variant<String, SanitizerElementNamespace>>> removeElements;
    std::optional<Vector<Variant<String, SanitizerElementNamespace>>> replaceWithChildrenElements;
    std::optional<Vector<SanitizerAttribute>> attributes;
    std::optional<Vector<SanitizerAttribute>> removeAttributes;
    std::optional<bool> comments;
    std::optional<bool> dataAttributes;
};

} // namespace WebCore
