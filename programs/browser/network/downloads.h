#pragma once
// What a page saves rather than shows, as a browser's downloads: the target
// of a link with a download attribute and a load WebCore turns into a
// download (FrameLoaderClient::startDownload), and a response the page's
// policy saves (convertMainResourceLoadToDownload: an attachment, or a type
// the browser cannot show; navigation.cpp). Each goes into the
// browser's /data/downloads, made when first needed: its durable volume,
// the one place a page writes that outlives a restart, where Shell finds
// it as /data/browser/downloads and a file control's chooser
// (panels/files.h) as /data/downloads, to upload it again.
// A file takes the name the link or the server gives, else the last part of
// its address, else "download", made safe (no folders, control characters,
// leading dots or characters other systems refuse; 96 bytes at most) with
// " (1)" and on where a name is taken, and an extension for its type when it
// has none. It is written as the body arrives, as "<name>.part" until it is
// whole. The desktop's top bar says when one is under way past a second, and
// when it ends or fails (browserNotice). A file holds 32 MiB at most, and
// the network gives a load two minutes (programs/http/client.cpp): a larger or slower
// download fails, its part removed. One under way ends with the page's
// process, its part left behind.
#include <wtf/Forward.h>
#include <wtf/text/ASCIILiteral.h>

namespace WebCore {
class DocumentLoader;
class ResourceRequest;
class ResourceResponse;
}

namespace SOS2 {
constexpr auto downloadsFolder = "/data/downloads"_s;

// A navigation WebCore saves: data: and the browser's own site at once,
// blob: from the page's blobs, http and https as the page's network loads
// go (network.cpp), with its identity and the browser's cookies.
// suggestedName is a download attribute's, else null.
void startDownload(const WebCore::ResourceRequest &, const WTF::String &suggestedName);
// A frame's main resource WebCore saves instead of showing, when its
// response came: the rest of its network load, or of its service worker's
// answer, goes into the file. One from elsewhere (a blob, the browser's own
// site) loads again.
void convertToDownload(WebCore::DocumentLoader &, const WebCore::ResourceRequest &,
                       const WebCore::ResourceResponse &);
}
