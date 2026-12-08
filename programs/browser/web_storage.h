#pragma once
#include <string>
#include <string_view>

namespace WTF {
class URL;
}

namespace WebCore {
struct PageConfiguration;
class ResourceRequest;
}

namespace SOS2 {
// Cookies, web storage and IndexedDB (configureDatabases, web_indexeddb.cpp).
void configureStorage(WebCore::PageConfiguration &);
void configureDatabases(WebCore::PageConfiguration &);
// The profile's durable cookies and local storage, once changes settle.
void saveStorage();
std::string requestCookies(const WebCore::ResourceRequest &, bool crossSiteRedirect);
void responseCookie(const WebCore::ResourceRequest &, std::string_view, bool crossSiteRedirect);
bool differentCookieSites(const WTF::URL &, const WTF::URL &);
}
