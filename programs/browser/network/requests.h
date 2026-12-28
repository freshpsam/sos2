#pragma once
#include "http/client.h"
#include <WebCore/ResourceRequest.h>
#include <WebCore/ResourceResponse.h>
#include <wtf/Expected.h>
#include <wtf/Seconds.h>

// From WebCore's requests to the HTTP client's and from its responses back:
// what loads of every kind go through, with the limits they all keep.
namespace SOS2 {
// Fetch's limit on a load's redirects, which WebCore keeps for the loads it
// drives (SubresourceLoader): synchronous loads and downloads follow theirs
// without it.
constexpr unsigned maximumRedirects = 20;

// The most a load takes.
constexpr Seconds loadTimeout = 120_s;

// Whether the network takes an http or https address: not one of the
// system's own hosts (.sos2.local), at most 8192 characters, and on a port and
// IP address fetch allows.
bool addressAllowed(const WTF::URL &);

// Header values are bytes (Fetch's byte sequences, JavaScript's ByteString):
// each character of a value is one byte, and each byte one character.
std::string headerBytes(const String &);

// The request as the transport sends it, or why it cannot be sent. Blob parts
// of a body are read from the page's blobs, files from the file system.
Expected<HTTP::Request, String> nativeRequest(const WebCore::ResourceRequest &,
                                              bool crossSiteRedirect);

// The response as WebCore sees it, its cookies stored. Without a type it is
// application/octet-stream, unless sniffed (sniffedType).
WebCore::ResourceResponse makeResponse(const WebCore::ResourceRequest &, const HTTP::Response &,
                                       bool crossSiteRedirect);

// Where a redirect leads, or why it is not followed. Cookies and
// authorization stay behind on another origin.
Expected<WebCore::ResourceRequest, String> redirectRequest(const WebCore::ResourceRequest &,
                                                           const WebCore::ResourceResponse &,
                                                           bool &crossSiteRedirect);

// A redirect status with a Location header, an empty one included.
bool isRedirect(const WebCore::ResourceResponse &);
}
