#pragma once
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

// Cookies as browsers take, keep and send them (RFC 6265bis): the sites they
// belong to, what a Set-Cookie header says, which cookies a jar keeps and which
// go with a request. The jar itself is in the profile's database (state.h).
namespace SOS2::State {
// Hosts supplied by WebKit are canonical ASCII/IDNA. Cookie sites are schemeful
// registrable domains; localStorage uses the complete scheme/host/port origin.
struct Address {
    std::string scheme, host, path = "/";
    unsigned port = 0; // Effective URL port: callers supply 80/443 when omitted.
    bool valid() const;

    bool secure() const { return scheme == "https"; }

    std::string origin() const;
};

std::string registrableDomain(std::string_view);
bool publicSuffix(std::string_view);
bool sameSite(const Address &, const Address &);

struct CookieContext {
    Address url, firstParty;
    bool sameSite = true, topLevel = false, safeMethod = true, dom = false, credentials = true;
};

enum class SameSite { None, Lax, Strict };

struct Cookie {
    std::string name, value, domain, path;
    bool hostOnly = true, secure = false, httpOnly = false;
    SameSite sameSite = SameSite::Lax;
    int64_t expires = 0, created = 0;

    bool identity(const Cookie &other) const {
        return name == other.name && domain == other.domain && path == other.path;
    }

    bool operator==(const Cookie &) const = default;

    size_t size() const { return name.size() + value.size() + domain.size() + path.size() + 64; }

    // Whether it is as parseCookie and addCookie make them.
    bool valid() const;
};

// The cookie that a Set-Cookie header, or a script, sets in context, or none
// if it may not. addCookie gives it its number.
std::optional<Cookie> parseCookie(const CookieContext &, std::string_view header, int64_t now);
// Puts a cookie that context set into jar, in place of the one it replaces,
// whose number it keeps; a new one takes the number given. False if a cookie
// in the jar forbids it. Expired ones go, and those past the limits.
bool addCookie(std::vector<Cookie> &jar, const CookieContext &, const Cookie &, int64_t number,
               int64_t now);
// The jar's cookies for a request to the context's address, or for its
// document.cookie, as the Cookie header names them.
std::string cookieHeader(const std::vector<Cookie> &jar, const CookieContext &, int64_t now);
}
