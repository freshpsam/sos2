#include "config.h"
#include "ResourceRequest.h"
#include "FormData.h"
#include "HTTPHeaderNames.h"
#include "ResourceResponse.h"
#include "NetworkStateNotifier.h"
#include <sos2.h>
#include <pal/text/TextEncoding.h>
#include <wtf/RunLoop.h>
#include <wtf/text/StringBuilder.h>

namespace WebCore {
void NetworkStateNotifier::updateStateWithoutNotifying() {
    user_net_info info{};
    m_isOnLine = !sos2_net_info(&info) && (info.flags & USER_NET_ADDRESS);
}

void NetworkStateNotifier::startObserving() {
    static auto *timer = new Timer([this] { updateState(); });
    timer->startRepeating(1_s);
}

// A suggested name without control characters or folder separators, or
// none. Named apart from ResourceResponseBase::sanitizeSuggestedFilename,
// which a member here would reach instead, and which calls back into
// platformSuggestedFilename.
static String cleanFileName(const String &raw) {
    if (raw.isEmpty()) return {};
    StringBuilder out;
    for (unsigned i = 0; i < raw.length(); ++i) {
        char16_t c = raw[i];
        if (c < 0x20 || c == 0x7f) continue;
        if (c == '/' || c == '\\') out.append('_');
        else out.append(c);
    }
    String result = out.toString().trim(isASCIIWhitespace<char16_t>);
    if (result.isEmpty() || result == "."_s || result == ".."_s) return {};
    return result;
}

// The file name a Content-Disposition gives: its filename* (RFC 6266:
// %-escaped UTF-8 or ISO-8859-1), else its filename. Servers send UTF-8
// there unescaped, which a header holds a byte a character (SOS2's
// web_network.cpp).
String ResourceResponse::platformSuggestedFilename() const {
    String header = httpHeaderField(HTTPHeaderName::ContentDisposition);
    String plain;
    for (auto parameter : StringView(header).split(';')) {
        size_t equals = parameter.find('=');
        if (equals == notFound) continue;
        auto key = parameter.left(equals).trim(isASCIIWhitespace<char16_t>);
        auto value = parameter.substring(equals + 1).trim(isASCIIWhitespace<char16_t>);
        if (equalLettersIgnoringASCIICase(key, "filename*"_s)) {
            // charset'language'bytes
            size_t first = value.find('\'');
            size_t second = first == notFound ? notFound : value.find('\'', first + 1);
            if (second == notFound) continue;
            bool utf8 = equalLettersIgnoringASCIICase(value.left(first), "utf-8"_s);
            auto name = cleanFileName(PAL::decodeURLEscapeSequences(
                value.substring(second + 1), utf8 ? PAL::UTF8Encoding() : PAL::Latin1Encoding()));
            if (!name.isEmpty()) return name;
        } else if (equalLettersIgnoringASCIICase(key, "filename"_s) && plain.isNull()) {
            if (value.length() < 2 || value[0] != '"' || value[value.length() - 1] != '"') {
                plain = value.toString();
                continue;
            }
            // A quoted string, a backslash escaping the character after it.
            StringBuilder unquoted;
            for (unsigned i = 1; i + 1 < value.length(); ++i) {
                if (value[i] == '\\' && i + 2 < value.length()) ++i;
                unquoted.append(value[i]);
            }
            plain = unquoted.toString();
        }
    }
    if (!plain.isNull() && plain.is8Bit())
        plain = String::fromUTF8WithLatin1Fallback(plain.span8());
    return cleanFileName(plain);
}

void ResourceRequest::updateFromDelegatePreservingOldProperties(const ResourceRequest &request) {
    auto oldPriority = priority();
    RefPtr<FormData> body = httpBody();
    bool hidden = hiddenFromInspector();
    auto oldRequester = requester();
    auto initiator = initiatorIdentifier();
    auto inspectorNode = inspectorInitiatorNodeIdentifier();
    *this = request;
    setPriority(oldPriority);
    setHTTPBody(WTF::move(body));
    setHiddenFromInspector(hidden);
    setRequester(oldRequester);
    setInitiatorIdentifier(initiator);
    if (inspectorNode) setInspectorInitiatorNodeIdentifier(*inspectorNode);
}
}
