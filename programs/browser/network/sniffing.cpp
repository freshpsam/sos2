#include "config.h"
#include "sniffing.h"
#include <WebCore/HTTPHeaderNames.h>
#include <WebCore/HTTPParsers.h>
#include <WebCore/MIMESniffer.h>
#include <WebCore/ResourceResponse.h>
#include <wtf/ASCIICType.h>
#include <wtf/text/ParsingUtilities.h>
#include <algorithm>
#include <string_view>

namespace SOS2 {
using namespace WebCore;
using namespace std::literals;

namespace {
struct Signature {
    std::string_view bytes, mask; // a mask's zero bytes take any byte
    ASCIILiteral type;
};

// The standard's image and archive patterns, and the byte order marks of
// text.
const Signature signatures[] = {
    {"%!PS-Adobe-"sv, {}, "application/postscript"_s},
    {"\xfe\xff\0\0"sv, "\xff\xff\0\0"sv, "text/plain"_s},
    {"\xff\xfe\0\0"sv, "\xff\xff\0\0"sv, "text/plain"_s},
    {"\xef\xbb\xbf\0"sv, "\xff\xff\xff\0"sv, "text/plain"_s},
    {"\0\0\x01\0"sv, {}, "image/x-icon"_s},
    {"\0\0\x02\0"sv, {}, "image/x-icon"_s},
    {"BM"sv, {}, "image/bmp"_s},
    {"GIF87a"sv, {}, "image/gif"_s},
    {"GIF89a"sv, {}, "image/gif"_s},
    {"RIFF\0\0\0\0WEBPVP"sv, "\xff\xff\xff\xff\0\0\0\0\xff\xff\xff\xff\xff\xff"sv, "image/webp"_s},
    {"\x89PNG\r\n\x1a\n"sv, {}, "image/png"_s},
    {"\xff\xd8\xff"sv, {}, "image/jpeg"_s},
};

const Signature archives[] = {
    {"\x1f\x8b\x08"sv, {}, "application/x-gzip"_s},
    {"PK\x03\x04"sv, {}, "application/zip"_s},
    {"Rar!\x1a\x07\0"sv, {}, "application/x-rar-compressed"_s},
};

bool matches(std::span<const uint8_t> bytes, const Signature &signature) {
    if (bytes.size() < signature.bytes.size()) return false;
    for (size_t i = 0; i < signature.bytes.size(); ++i) {
        uint8_t mask = signature.mask.empty() ? 0xff : uint8_t(signature.mask[i]);
        if ((bytes[i] & mask) != uint8_t(signature.bytes[i])) return false;
    }
    return true;
}

// Markup a page may run as: the standard's tags, in any case, after
// whitespace and before a space or '>'.
const std::string_view markupTags[] = {
    "<!DOCTYPE HTML"sv,
    "<HTML"sv,
    "<HEAD"sv,
    "<SCRIPT"sv,
    "<IFRAME"sv,
    "<H1"sv,
    "<DIV"sv,
    "<FONT"sv,
    "<TABLE"sv,
    "<A"sv,
    "<STYLE"sv,
    "<TITLE"sv,
    "<B"sv,
    "<BODY"sv,
    "<BR"sv,
    "<P"sv,
    "<!--"sv,
};
}

bool needsSniffing(const ResourceResponse &response) {
    auto mime = extractMIMETypeFromMediaType(response.httpHeaderField(HTTPHeaderName::ContentType));
    return mime.isEmpty() || equalLettersIgnoringASCIICase(mime, "unknown/unknown"_s) ||
           equalLettersIgnoringASCIICase(mime, "application/unknown"_s) || mime == "*/*"_s;
}

String sniffedType(std::span<const uint8_t> bytes, bool scriptable) {
    bytes = bytes.first(std::min(bytes.size(), sniffLength));
    if (scriptable) {
        auto text = bytes;
        skipWhile<isASCIIWhitespace>(text);
        for (auto tag : markupTags)
            if (text.size() > tag.size() && (text[tag.size()] == ' ' || text[tag.size()] == '>') &&
                spanHasPrefixIgnoringASCIICase(text, std::span(tag)))
                return "text/html"_s;
        if (spanHasPrefix(text, "<?xml"_span)) return "text/xml"_s;
        if (spanHasPrefix(bytes, "%PDF-"_span)) return "application/pdf"_s;
    }
    for (auto &signature : signatures)
        if (matches(bytes, signature)) return signature.type;
    if (auto media = MIMESniffer::getMIMETypeFromContent(bytes); !media.isEmpty()) return media;
    for (auto &signature : archives)
        if (matches(bytes, signature)) return signature.type;
    bool binary = std::any_of(bytes.begin(), bytes.end(), [](uint8_t c) {
        return c <= 0x08 || c == 0x0b || (c >= 0x0e && c <= 0x1a) || (c >= 0x1c && c <= 0x1f);
    });
    return binary ? "application/octet-stream"_s : "text/plain"_s;
}
}
