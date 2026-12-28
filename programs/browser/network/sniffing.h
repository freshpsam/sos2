#pragma once
#include <wtf/text/WTFString.h>
#include <span>

namespace WebCore {
class ResourceResponse;
}

namespace SOS2 {
// A response that names no type, or an unknown one, takes the type its first
// bytes show (MIME Sniffing, its rules for an unknown type): pages and
// subresources, not XMLHttpRequest or fetch(), which do not sniff.
constexpr size_t sniffLength = 1445;
bool needsSniffing(const WebCore::ResourceResponse &);
// scriptable: also the types that a page may run as.
String sniffedType(std::span<const uint8_t> bytes, bool scriptable);
}
