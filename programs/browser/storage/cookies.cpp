#include "cookies.h"
#include "http/client.h"
#include <algorithm>
#include <chrono>
#include <map>
#include <unicode/utf8.h>

namespace SOS2::State {
namespace {
constexpr std::string_view suffixes[] = {
#include "publicsuffix/rules.inc"
};

using HTTP::lower;
using HTTP::trim;

bool hostValid(std::string_view host) {
    if (host.empty() || host.size() > 253 || host.front() == '.' || host.find("..") != host.npos)
        return false;
    for (char c : host)
        if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.'))
            return false;
    return true;
}

bool ipAddress(std::string_view host) { return host.find_first_not_of("0123456789.") == host.npos; }

bool domainMatches(std::string_view host, std::string_view domain) {
    return host == domain ||
           (!ipAddress(host) && host.size() > domain.size() && host.ends_with(domain) &&
            host[host.size() - domain.size() - 1] == '.');
}

bool pathMatches(std::string_view request, std::string_view cookie) {
    return request == cookie || (request.starts_with(cookie) &&
                                 (cookie.ends_with('/') || (request.size() > cookie.size() &&
                                                            request[cookie.size()] == '/')));
}

size_t suffixLength(std::string_view host) {
    if (host.empty()) return 0;
    // A DNS root dot stays part of the site identity but not the PSL lookup.
    if (host.ends_with('.')) return suffixLength(host.substr(0, host.size() - 1)) + 1;
    auto has = [](std::string_view value) {
        return std::binary_search(std::begin(suffixes), std::end(suffixes), value);
    };
    size_t result = host.size() - host.rfind('.') - 1;
    if (host.find('.') == host.npos) result = host.size();
    for (size_t at = 0; at < host.size();) {
        auto part = host.substr(at);
        auto dot = part.find('.');
        if (has("!" + std::string(part))) return dot == part.npos ? 0 : part.size() - dot - 1;
        if (part == "sos2.local" || has(part)) result = std::max(result, part.size());
        if (dot == part.npos) break;
        if (has("*." + std::string(part.substr(dot + 1)))) result = std::max(result, part.size());
        at += dot + 1;
    }
    return result;
}

// Whether text is UTF-8, which document.cookie reads back as a string.
bool utf8(std::string_view text) {
    auto bytes = reinterpret_cast<const uint8_t *>(text.data());
    for (int32_t i = 0, length = static_cast<int32_t>(text.size()); i < length;) {
        UChar32 c;
        U8_NEXT(bytes, i, length, c); // negative for an ill-formed sequence
        if (c < 0) return false;
    }
    return true;
}

// Whether a lowered cookie name has a prefix that holds its cookie to more
// (RFC 6265bis 4.1.3).
bool prefixed(std::string_view lowered) {
    return lowered.starts_with("__secure-") || lowered.starts_with("__host-") ||
           lowered.starts_with("__http-");
}

// A cookie's name and value as browsers take them (RFC 6265bis 5.6, 5.7):
// UTF-8 without controls (tabs too: no request header may carry one) or ';',
// and no '=' in the name. A name may be empty but not with the value, and a
// nameless cookie must not read as a prefixed one in the Cookie header.
bool cookiePair(std::string_view name, std::string_view value) {
    if (name.size() + value.size() > 4096 || (name.empty() && value.empty()) || !utf8(name) ||
        !utf8(value))
        return false;
    for (unsigned char c : name)
        if (c < 32 || c == 127 || c == ';' || c == '=') return false;
    for (unsigned char c : value)
        if (c < 32 || c == 127 || c == ';') return false;
    return !name.empty() || !prefixed(lower(value.substr(0, 9)));
}

std::optional<int> digits(std::string_view value, unsigned minimum, unsigned maximum) {
    unsigned count = 0;
    int result = 0;
    while (count < value.size() && value[count] >= '0' && value[count] <= '9') {
        if (count >= maximum) return {};
        result = result * 10 + value[count++] - '0';
    }
    if (count < minimum) return {};
    return result;
}

std::optional<int64_t> cookieDate(std::string_view input) {
    std::optional<int> day, month, year;
    int hour = -1, minute = -1, second = -1;
    auto delimiter = [](unsigned char c) {
        return c == 9 || (c >= 0x20 && c <= 0x2f) || (c >= 0x3b && c <= 0x40) ||
               (c >= 0x5b && c <= 0x60) || (c >= 0x7b && c <= 0x7e);
    };
    while (!input.empty()) {
        while (!input.empty() && delimiter(input.front())) input.remove_prefix(1);
        size_t count = 0;
        while (count < input.size() && !delimiter(input[count])) ++count;
        auto token = input.substr(0, count);
        input.remove_prefix(count);
        if (token.empty()) continue;
        auto a = token.find(':'), b = a == token.npos ? a : token.find(':', a + 1);
        if (hour < 0 && a != token.npos && b != token.npos) {
            auto h = digits(token.substr(0, a), 1, 2),
                 m = digits(token.substr(a + 1, b - a - 1), 1, 2),
                 s = digits(token.substr(b + 1), 1, 2);
            if (h && m && s && a <= 2 && b - a - 1 <= 2) {
                hour = *h;
                minute = *m;
                second = *s;
                continue;
            }
        }
        if (!day)
            if (auto n = digits(token, 1, 2)) {
                day = n;
                continue;
            }
        if (!month && token.size() >= 3) {
            auto name = lower(token.substr(0, 3));
            auto index = std::string_view("janfebmaraprmayjunjulaugsepoctnovdec").find(name);
            if (index != std::string_view::npos && index % 3 == 0) {
                month = int(index / 3) + 1;
                continue;
            }
        }
        if (!year) year = digits(token, 2, 4);
    }
    if (!day || !month || !year || hour < 0 || hour > 23 || minute < 0 || minute > 59 ||
        second < 0 || second > 59)
        return {};
    int y = *year;
    if (y >= 70 && y <= 99) y += 1900;
    else if (y < 70) y += 2000;
    std::chrono::year_month_day date{std::chrono::year(y), std::chrono::month(*month),
                                     std::chrono::day(*day)};
    if (y < 1601 || !date.ok()) return {};
    int64_t days = std::chrono::sys_days(date).time_since_epoch().count();
    return days * 86400 + hour * 3600 + minute * 60 + second;
}

bool allowedContext(const CookieContext &context) {
    return context.credentials && context.url.valid() &&
           (context.topLevel || sameSite(context.url, context.firstParty));
}
}

bool Address::valid() const {
    return (scheme == "http" || scheme == "https") && hostValid(host) && port <= 65535 &&
           !path.empty() && path.front() == '/';
}

std::string Address::origin() const {
    return valid() ? scheme + "://" + host + ":" + std::to_string(port) : std::string();
}

bool publicSuffix(std::string_view host) {
    return hostValid(host) && !ipAddress(host) && suffixLength(host) == host.size();
}

std::string registrableDomain(std::string_view host) {
    if (!hostValid(host) || ipAddress(host)) return std::string(host);
    auto length = suffixLength(host);
    if (length >= host.size()) return std::string(host);
    auto separator = host.rfind('.', host.size() - length - 2);
    return std::string(host.substr(separator == host.npos ? 0 : separator + 1));
}

bool sameSite(const Address &a, const Address &b) {
    return a.valid() && b.valid() && a.scheme == b.scheme &&
           registrableDomain(a.host) == registrableDomain(b.host);
}

bool Cookie::valid() const {
    return cookiePair(name, value) && hostValid(domain) &&
           (hostOnly || (!publicSuffix(domain) && !ipAddress(domain))) && path.starts_with('/') &&
           path.size() <= 1024 && expires >= 0 && created >= 0 && created != INT64_MAX;
}

std::optional<Cookie> parseCookie(const CookieContext &context, std::string_view header,
                                  int64_t now) {
    if (!allowedContext(context) || header.size() > 8192 || now < 1 ||
        now > INT64_MAX - 400 * 86400 || HTTP::controls(header))
        return {};
    auto first = header.find(';');
    auto pair = header.substr(0, first);
    auto equal = pair.find('=');
    Cookie result;
    // Without '=', a nameless cookie: all of it is the value.
    if (equal != pair.npos) result.name = trim(pair.substr(0, equal));
    result.value = trim(equal == pair.npos ? pair : pair.substr(equal + 1));
    if (!cookiePair(result.name, result.value)) return {};
    result.domain = context.url.host;
    auto slash = context.url.path.rfind('/');
    result.path = slash == std::string::npos || !slash ? "/" : context.url.path.substr(0, slash);
    std::optional<int64_t> expires, maxAge;
    std::string domain;
    bool rootPath = false, partitioned = false;
    while (first != header.npos) {
        header.remove_prefix(first + 1);
        first = header.find(';');
        auto part = trim(header.substr(0, first));
        equal = part.find('=');
        auto name = lower(trim(part.substr(0, equal)));
        auto value = equal == part.npos ? std::string_view() : trim(part.substr(equal + 1));
        if (name == "domain") {
            if (value.size() > 1 && value.starts_with('.')) value.remove_prefix(1);
            domain = lower(value);
        } else if (name == "path") {
            if (value.starts_with('/')) {
                result.path = value;
                rootPath = value == "/";
            }
        } else if (name == "secure") result.secure = true;
        else if (name == "httponly") result.httpOnly = true;
        else if (name == "partitioned") partitioned = true;
        else if (name == "samesite") {
            auto mode = lower(value);
            result.sameSite = mode == "none"     ? SameSite::None
                              : mode == "strict" ? SameSite::Strict
                                                 : SameSite::Lax;
        } else if (name == "expires") {
            if (auto date = cookieDate(value)) expires = date;
        } else if (name == "max-age" && !value.empty()) {
            bool negative = value.front() == '-';
            if (negative) value.remove_prefix(1);
            if (value.empty() || value.find_first_not_of("0123456789") != value.npos) continue;
            int64_t seconds = 0;
            for (char c : value) seconds = std::min<int64_t>(400 * 86400, seconds * 10 + c - '0');
            maxAge = negative ? 0 : seconds;
        }
    }
    // The last Domain attribute counts, and an empty one is as none (RFC
    // 6265bis 5.7). An IP address or a public suffix is only its own host's.
    if (!domain.empty()) {
        if (!hostValid(domain) || domain.ends_with('.') || !domainMatches(context.url.host, domain))
            return {};
        if (!ipAddress(domain) && !publicSuffix(domain)) {
            result.domain = std::move(domain);
            result.hostOnly = false;
        } else if (domain != context.url.host) return {};
    }
    // Every cookie here is its own site's alone (allowedContext), as a
    // partitioned one is, which must be secure.
    if (result.path.size() > 1024 || (partitioned && !result.secure) ||
        (context.dom && result.httpOnly) || (result.secure && !context.url.secure()) ||
        (result.sameSite == SameSite::None && !result.secure))
        return {};
    for (unsigned char c : result.path)
        if (c < 32 || c == 127) return {};
    auto prefix = lower(result.name);
    if (prefixed(prefix) && (!result.secure || !context.url.secure())) return {};
    if (prefix.starts_with("__host-") && (!result.hostOnly || !rootPath)) return {};
    if ((prefix.starts_with("__http-") || prefix.starts_with("__host-http-")) &&
        (!result.httpOnly || context.dom))
        return {};
    // Cross-site responses in embedded contexts cannot set Lax/Strict cookies.
    if (!context.topLevel && !context.sameSite && result.sameSite != SameSite::None) return {};
    if (maxAge) result.expires = *maxAge ? now + *maxAge : 1;
    else if (expires) result.expires = std::max<int64_t>(1, std::min(*expires, now + 400 * 86400));
    return result;
}

bool addCookie(std::vector<Cookie> &jar, const CookieContext &context, const Cookie &c,
               int64_t number, int64_t now) {
    std::erase_if(jar, [&](const Cookie &old) { return old.expires && old.expires <= now; });
    for (const auto &old : jar) {
        if (context.dom && old.httpOnly && c.identity(old)) return false;
        if (!context.url.secure() && old.secure && c.name == old.name &&
            (domainMatches(c.domain, old.domain) || domainMatches(old.domain, c.domain)) &&
            (pathMatches(c.path, old.path) || pathMatches(old.path, c.path)))
            return false;
    }
    auto at = std::find_if(jar.begin(), jar.end(),
                           [&](const Cookie &old) { return c.identity(old); });
    Cookie added = c;
    added.created = at == jar.end() ? number : at->created;
    if (at != jar.end()) jar.erase(at);
    if (!added.expires || added.expires > now) jar.push_back(added);
    auto site = registrableDomain(c.domain);
    // RFC 6265bis 5.7: evict non-secure cookies before secure cookies,
    // oldest first within each priority tier.
    auto evictFrom = [&](std::string_view targetSite) {
        auto candidate = jar.end();
        for (auto it = jar.begin(); it != jar.end(); ++it) {
            if (!targetSite.empty() && registrableDomain(it->domain) != targetSite) continue;
            if (candidate == jar.end() || (!it->secure && candidate->secure) ||
                (it->secure == candidate->secure && it->created < candidate->created))
                candidate = it;
        }
        return candidate;
    };
    while (std::count_if(jar.begin(), jar.end(), [&](const Cookie &item) {
               return registrableDomain(item.domain) == site;
           }) > 180)
        jar.erase(evictFrom(site));
    size_t size = 0;
    for (const auto &item : jar) size += item.size();
    while (jar.size() > 1024 || size > 2 * 1024 * 1024) {
        bool byBytes = size > 2 * 1024 * 1024;
        std::map<std::string, size_t> usage;
        for (const auto &item : jar)
            usage[registrableDomain(item.domain)] += byBytes ? item.size() : 1;
        std::string heaviest;
        size_t highest = 0;
        for (const auto &[domain, weight] : usage)
            if (weight > highest) {
                highest = weight;
                heaviest = domain;
            }
        auto victim = evictFrom(heaviest);
        size -= victim->size();
        jar.erase(victim);
    }
    return true;
}

std::string cookieHeader(const std::vector<Cookie> &jar, const CookieContext &context,
                         int64_t now) {
    if (!allowedContext(context)) return {};
    bool same = context.sameSite && sameSite(context.url, context.firstParty);
    std::vector<const Cookie *> matching;
    for (const auto &c : jar) {
        // Without wall time (now<1) expiry is unknown, and parseCookie already
        // drops every Set-Cookie including deletions: send session cookies only.
        if ((c.expires && (now < 1 || c.expires <= now)) ||
            (c.secure && !context.url.secure()) || (context.dom && c.httpOnly))
            continue;
        if ((c.hostOnly ? context.url.host != c.domain
                        : !domainMatches(context.url.host, c.domain)) ||
            !pathMatches(context.url.path, c.path))
            continue;
        if (!context.dom && !same &&
            (c.sameSite == SameSite::Strict ||
             (c.sameSite == SameSite::Lax && !(context.topLevel && context.safeMethod))))
            continue;
        matching.push_back(&c);
    }
    std::sort(matching.begin(), matching.end(), [](const Cookie *a, const Cookie *b) {
        return a->path.size() != b->path.size() ? a->path.size() > b->path.size()
                                                : a->created < b->created;
    });
    std::string result;
    for (auto *cookie : matching) {
        if (result.size() + cookie->name.size() + cookie->value.size() + 3 > 16 * 1024) break;
        if (!result.empty()) result += "; ";
        if (!cookie->name.empty()) {
            result += cookie->name;
            result += '=';
        }
        result += cookie->value;
    }
    return result;
}
}
