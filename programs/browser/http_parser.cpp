#include "http_client.h"
#include <algorithm>
#include <charconv>
#include <limits>

namespace SOS2::HTTP {
std::string lower(std::string_view text) {
    std::string value(text);
    for (char &c : value)
        if (c >= 'A' && c <= 'Z') c += 32;
    return value;
}

std::string_view trim(std::string_view value) {
    while (!value.empty() && (value.front() == ' ' || value.front() == '\t'))
        value.remove_prefix(1);
    while (!value.empty() && (value.back() == ' ' || value.back() == '\t')) value.remove_suffix(1);
    return value;
}

// The trimmed items of a comma-separated field value, empty ones included.
static std::vector<std::string_view> items(std::string_view value) {
    std::vector<std::string_view> result;
    for (;;) {
        size_t comma = value.find(',');
        result.push_back(trim(value.substr(0, comma)));
        if (comma == std::string_view::npos) return result;
        value.remove_prefix(comma + 1);
    }
}

// The fields that frame the body, which must never be guessed at.
static bool framing(std::string_view name) {
    return name == "content-length" || name == "transfer-encoding";
}

static bool token(std::string_view text) {
    if (text.empty()) return false;
    for (unsigned char c : text)
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
              std::string_view("!#$%&'*+-.^_`|~").find(c) != std::string_view::npos))
            return false;
    return true;
}

std::string combinedHeader(const Headers &headers, std::string_view name) {
    std::string value;
    bool first = true;
    for (auto &[field, text] : headers)
        if (std::equal(field.begin(), field.end(), name.begin(), name.end(),
                       [](char a, char b) { return (a >= 'A' && a <= 'Z' ? a + 32 : a) == b; })) {
            if (!std::exchange(first, false)) value += ", ";
            value += text;
        }
    return value;
}

std::string Response::header(std::string_view name) const { return combinedHeader(headers, name); }

void Parser::fail(const char *why) {
    failure = why;
    state = Failed;
}

void Parser::append(const uint8_t *data, size_t length) {
    if (length > maximumBody - receivedBody) {
        fail("HTTP body exceeds resource limit");
        return;
    }
    receivedBody += length;
    response.body.insert(response.body.end(), data, data + length);
}

void Parser::headers() {
    // The block's lines, each ended by a LF, a CR before it dropped: a
    // recipient may end lines at a bare LF (RFC 9112 2.2), as browsers do.
    // The last is the empty line that ends the block.
    std::vector<std::string_view> lines;
    for (size_t at = 0, end; at < pending.size(); at = end + 1) {
        end = pending.find('\n', at);
        auto line = std::string_view(pending).substr(at, end - at);
        if (line.ends_with('\r')) line.remove_suffix(1);
        lines.push_back(line);
    }
    lines.pop_back();
    std::string_view status = lines.front();
    if (status.size() < 12 ||
        (status.substr(0, 9) != "HTTP/1.1 " && status.substr(0, 9) != "HTTP/1.0 ") ||
        (status.size() > 12 && status[12] != ' ') || status[9] < '1' || status[9] > '9' ||
        status[10] < '0' || status[10] > '9' || status[11] < '0' || status[11] > '9') {
        fail("Invalid HTTP status line");
        return;
    }
    response.status = (status[9] - '0') * 100 + (status[10] - '0') * 10 + status[11] - '0';
    bool http11 = status.substr(0, 8) == "HTTP/1.1";
    for (unsigned char c : status)
        if ((c < 32 && c != '\t') || c == 127) {
            fail("Invalid HTTP status text");
            return;
        }
    response.reason = status.size() > 12 ? std::string(status.substr(13)) : "";
    bool bodyless = head || response.status == 204 || response.status == 304;
    bool lengthSeen = false, transferSeen = false;
    uint64_t length = 0;
    // Whether the last line was a field, which an obs-fold line continues.
    bool continuable = false;
    for (size_t index = 1; index < lines.size(); ++index) {
        auto line = lines[index];
        // Values may hold control characters, as other browsers take them
        // (Fetch's header value), but not NUL or a CR inside a line.
        if (line.find_first_of(std::string_view("\0\r", 2)) != std::string_view::npos) {
            fail("Invalid HTTP header");
            return;
        }
        // An obs-fold line goes on with the last field's value after a space
        // (RFC 9112 5.2), or is skipped with the line it continues. Folded
        // framing would be ambiguous.
        if (line.starts_with(' ') || line.starts_with('\t')) {
            if (!continuable) continue;
            auto &[name, value] = response.headers.back();
            if (framing(name)) {
                fail("Folded HTTP framing header");
                return;
            }
            if (auto more = trim(line); !more.empty()) {
                if (!value.empty()) value += ' ';
                value += more;
            }
            continue;
        }
        // Skip a line that is no field and trim a space before the colon, as
        // other browsers do, but fail rather than guess at the body's framing.
        auto colon = line.find(':');
        auto name = lower(trim(line.substr(0, colon)));
        bool field = colon != std::string_view::npos && token(name);
        if (framing(name) && (!field || name.size() != colon)) {
            fail("Invalid HTTP header name");
            return;
        }
        if (!field) {
            continuable = false;
            continue;
        }
        auto value = trim(line.substr(colon + 1));
        if (name == "content-length") {
            // One length repeated, in a list or in several fields, is that
            // length (RFC 9112 6.3); different ones are ambiguous framing.
            for (auto item : items(value)) {
                uint64_t declared = 0;
                auto result = std::from_chars(item.data(), item.data() + item.size(), declared);
                if (result.ec != std::errc() || result.ptr != item.data() + item.size() ||
                    (lengthSeen && declared != length)) {
                    fail("Duplicate or invalid Content-Length");
                    return;
                }
                length = declared;
                lengthSeen = true;
            }
            if (!bodyless && length > maximumBody) {
                fail("Invalid or excessive Content-Length");
                return;
            }
            // Representation metadata can exceed size_t on ARM32. No body
            // bytes are expected for HEAD/204/304, so never narrow that value.
            remaining = bodyless ? 0 : static_cast<size_t>(length);
        }
        if (name == "transfer-encoding") {
            // Only chunked, though some servers repeat it.
            for (auto item : items(value))
                if (lower(item) != "chunked") {
                    fail("Unsupported Transfer-Encoding");
                    return;
                }
            transferSeen = true;
        }
        response.headers.emplace_back(std::move(name), value);
        continuable = true;
    }
    if (transferSeen && lengthSeen) {
        fail("Ambiguous HTTP response framing");
        return;
    }
    if (response.status < 200) {
        if (response.status == 101 || ++interim > 8 || lengthSeen || transferSeen) {
            fail("Unsupported HTTP interim response");
            return;
        }
        response = {};
        remaining = 0;
        state = HeadersState;
        return;
    }
    if (bodyless) state = Done;
    else if (transferSeen) state = ChunkSize;
    else if (lengthSeen) state = remaining ? Fixed : Done;
    else state = UntilClose;
    finalHeaders = true;
    bool close = false, keepAlive = false;
    auto connection = lower(response.header("connection"));
    for (auto name : items(connection)) {
        close |= name == "close";
        keepAlive |= name == "keep-alive";
    }
    response.persistent = state != UntilClose && !close && (http11 || keepAlive);
}

void Parser::feed(const uint8_t *data, size_t length) {
    while (length && state != Failed) {
        if (state == Done) {
            // Bytes past the end of the response, such as a body for HEAD, 204
            // or 304 or a CRLF after the last chunk, are discarded (RFC 9112
            // 6.3). They are out of the socket, where reusable() would see
            // them, so the connection must not be reused.
            response.persistent = false;
            return;
        }
        if (state == Fixed || state == ChunkBody || state == UntilClose) {
            size_t take = state == UntilClose ? length : std::min(length, remaining);
            append(data, take);
            if (state == Failed) return;
            data += take;
            length -= take;
            if (state != UntilClose) {
                remaining -= take;
                if (!remaining) state = state == Fixed ? Done : ChunkEnd;
            }
            continue;
        }
        char c = *data++;
        --length;
        if (++metadata > maximumHeaders) {
            fail("HTTP metadata exceeds limit");
            return;
        }
        pending += c;
        if (state == HeadersState) {
            // Interim and final header blocks share one budget. After the final
            // headers, each chunk-size line (and the last one with its
            // trailers) gets its own, so small chunks can't exhaust it.
            if (c == '\n' && (pending.ends_with("\n\n") || pending.ends_with("\n\r\n"))) {
                headers();
                pending.clear();
                if (finalHeaders) metadata = 0;
            }
            continue;
        }
        if (state == ChunkEnd) {
            // A chunk's data ends with a CRLF, or a bare LF.
            if (c == '\r' && pending.size() == 1) continue;
            if (c != '\n') {
                fail("Invalid chunk delimiter");
                return;
            }
            pending.clear();
            state = ChunkSize;
            metadata = 0;
            continue;
        }
        if (c != '\n') continue;
        std::string_view line(pending.data(), pending.size() - 1);
        if (line.ends_with('\r')) line.remove_suffix(1);
        if (state == Trailers) {
            if (line.empty()) state = Done;
            else {
                auto colon = line.find(':');
                if (colon == std::string_view::npos || !token(line.substr(0, colon))) {
                    fail("Invalid HTTP trailer");
                    return;
                }
                auto name = lower(line.substr(0, colon));
                if (name == "content-length" || name == "transfer-encoding" ||
                    name == "content-encoding") {
                    fail("Forbidden HTTP trailer");
                    return;
                }
                for (unsigned char byte : line)
                    if ((byte < 32 && byte != '\t') || byte == 127) {
                        fail("Invalid HTTP trailer");
                        return;
                    }
            }
        } else {
            auto semi = line.find(';');
            auto size = line.substr(0, semi);
            // Whitespace may follow the size, before any extension (RFC 9112 7.1.1).
            while (!size.empty() && (size.back() == ' ' || size.back() == '\t'))
                size.remove_suffix(1);
            if (size.empty() || size.size() > 8) {
                fail("Invalid HTTP chunk size");
                return;
            }
            auto result = std::from_chars(size.data(), size.data() + size.size(), remaining, 16);
            if (result.ec != std::errc() || result.ptr != size.data() + size.size() ||
                remaining > maximumBody - receivedBody) {
                fail("Invalid or excessive HTTP chunk");
                return;
            }
            for (unsigned char byte : line)
                if ((byte < 32 && byte != '\t') || byte == 127) {
                    fail("Invalid HTTP chunk extension");
                    return;
                }
            state = remaining ? ChunkBody : Trailers;
        }
        pending.clear();
    }
}

void Parser::eof() {
    // Headers the server ended by closing the connection, without the empty
    // line, end there with no body, as other browsers take them.
    if (state == HeadersState && pending.find('\n') != std::string::npos) {
        if (!pending.ends_with('\n')) pending += '\n';
        pending += '\n';
        headers();
        pending.clear();
    }
    if (state == UntilClose) state = Done;
    else if (state != Done && state != Failed) fail("Truncated HTTP response");
}
}
