#pragma once
#include <cstdint>
#include <string>
#include <string_view>

namespace WTF {
class String;
class URL;
}

namespace WebCore {
struct ClientOrigin;
class Page;
struct PageConfiguration;
class ResourceRequest;
class SecurityOriginData;
}

namespace SOS2 {
// A string's UTF-8 bytes and UTF-16 code units, as the profile's database
// keeps them (web_state.h).
std::string utf8(const WTF::String &);
std::u16string utf16(const WTF::String &);

// The database that pages share for the profile (web_state.h).
inline constexpr const char *profileDatabase = "/session/state.sqlite3";
// Cookies, web storage, IndexedDB (configureDatabases, web_indexeddb.cpp),
// the Cache API (web_cachestorage.cpp) and navigator.storage
// (web_filesystem.cpp).
void configureStorage(WebCore::PageConfiguration &);
void configureDatabases(WebCore::PageConfiguration &);
// A closed window's session storage goes (web_main.cpp).
void closeStorage(WebCore::Page &);
// Opens the profile's database in this process if it is not yet, so that the
// storage queue (web_filesystem.h) finds it set up and this process saves
// what the queue changes in it: on the main thread.
void openProfile();
// The origin's name in local storage, as web_state counts its bytes.
std::string localStorageOrigin(const WebCore::SecurityOriginData &);
// What this process's IndexedDB databases asked to store for an origin, on
// the main thread.
uint64_t indexedDBBytes(const WebCore::ClientOrigin &);
// The profile's durable cookies and local storage, once changes settle.
void saveStorage();
std::string requestCookies(const WebCore::ResourceRequest &, bool crossSiteRedirect);
void responseCookie(const WebCore::ResourceRequest &, std::string_view, bool crossSiteRedirect);
bool differentCookieSites(const WTF::URL &, const WTF::URL &);
// Clear-Site-Data, on the main thread: "cookies" for the site of an address,
// and "storage" for a partition: its web storage, IndexedDB databases, caches,
// files and service workers.
void clearCookies(const WTF::URL &);
void clearStorage(const WebCore::ClientOrigin &);
// The partition's IndexedDB databases in this process (web_indexeddb.cpp).
void clearIndexedDB(const WebCore::ClientOrigin &);
}
