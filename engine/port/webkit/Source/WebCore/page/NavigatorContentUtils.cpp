#include "config.h"
#include "NavigatorContentUtils.h"

#include "Document.h"
#include "Navigator.h"
#include "SecurityOrigin.h"
#include <wtf/SortedArrayMap.h>

namespace WebCore {

// https://html.spec.whatwg.org/multipage/system-state.html#normalize-protocol-handler-parameters
ExceptionOr<void> NavigatorContentUtils::registerProtocolHandler(Navigator& navigator, const String& scheme, const String& url)
{
    // The safelist, with whatwg/html#5482's schemes.
    static constexpr SortedArraySet safelistedSchemes { WTF::toArray<ComparableASCIILiteral>({
        "bitcoin"_s, "cabal"_s, "dat"_s, "did"_s, "dweb"_s, "ethereum"_s, "ftp"_s, "ftps"_s, "geo"_s, "hyper"_s, "im"_s, "ipfs"_s, "ipns"_s, "irc"_s, "ircs"_s,
        "magnet"_s, "mailto"_s, "matrix"_s, "mms"_s, "news"_s, "nntp"_s, "openpgp4fpr"_s, "sftp"_s, "sip"_s, "sms"_s, "smsto"_s, "ssb"_s, "ssh"_s, "tel"_s,
        "urn"_s, "webcal"_s, "wtai"_s, "xmpp"_s,
    }) };
    auto lowercaseScheme = scheme.convertToASCIILowercase();
    bool isWebScheme = lowercaseScheme.length() > 4 && lowercaseScheme.startsWith("web+"_s);
    for (unsigned i = 4; isWebScheme && i < lowercaseScheme.length(); ++i)
        isWebScheme = isASCIILower(lowercaseScheme[i]);
    if (!isWebScheme && !safelistedSchemes.contains(lowercaseScheme))
        return Exception { ExceptionCode::SecurityError, "The scheme is neither safelisted nor \"web+\" and ASCII letters"_s };
    if (!url.contains("%s"_s))
        return Exception { ExceptionCode::SyntaxError, "The URL does not contain \"%s\""_s };
    RefPtr document = navigator.document();
    if (!document)
        return Exception { ExceptionCode::InvalidStateError };
    auto handlerURL = document->encodingParseURL(url);
    if (!handlerURL.isValid())
        return Exception { ExceptionCode::SyntaxError, "The URL is not valid"_s };
    if (!handlerURL.protocolIsInHTTPFamily() || !protect(document->securityOrigin())->isSameOriginAs(SecurityOrigin::create(handlerURL)))
        return Exception { ExceptionCode::SecurityError, "The URL is not of the document's origin"_s };
    return { };
}

} // namespace WebCore
