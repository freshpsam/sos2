#include "config.h"
#include "downloads.h"
#include "network.h"
#include "requests.h"
#include "browser/desktop.h"
#include "local_site.h"
#include "browser/storage/files.h"
#include "browser/workers/service_workers.h"
#include <WebCore/DataURLDecoder.h>
#include <WebCore/DocumentLoader.h>
#include <WebCore/HTTPHeaderNames.h>
#include <WebCore/MIMETypeRegistry.h>
#include <WebCore/NetworkLoadMetrics.h>
#include <WebCore/ResourceError.h>
#include <WebCore/ResourceHandle.h>
#include <WebCore/ResourceHandleClient.h>
#include <WebCore/SharedBuffer.h>
#include <WebCore/SubresourceLoader.h>
#include <WebCore/Timer.h>
#include <pal/text/TextEncoding.h>
#include <wtf/MainThread.h>
#include <wtf/RunLoop.h>
#include <wtf/text/MakeString.h>
#include <wtf/text/StringBuilder.h>
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <sys/statvfs.h>
#include <unistd.h>

namespace SOS2 {
using namespace WebCore;

namespace {
// The UTF-8 bytes of a name, with room for " (99).part" in a path of
// USER_PATH_MAX (127) bytes below the folder.
constexpr size_t longestName = 96;

// A name with what other systems refuse in one replaced, and the dots and
// spaces around it gone, so no name is hidden or a folder's.
String safeName(const String &name) {
    StringBuilder safe;
    for (unsigned i = 0; i < name.length(); ++i) {
        char16_t c = name[i];
        bool refused = c < 0x20 || c == 0x7f || (c < 0x80 && strchr("/\\:*?\"<>|", int(c)));
        safe.append(refused ? char16_t('_') : c);
    }
    return safe.toString().trim([](char16_t c) { return c == ' ' || c == '.'; });
}

// What a download is called: see downloads.h.
String fileName(const String &suggested, const ResourceResponse &response, const URL &url) {
    auto name = safeName(suggested);
    if (name.isEmpty()) name = safeName(response.suggestedFilename());
    if (name.isEmpty() && url.protocolIsInHTTPFamily())
        name = safeName(PAL::decodeURLEscapeSequences(url.lastPathComponent()));
    if (name.isEmpty()) name = "download"_s;
    if (name.find('.') == notFound) {
        auto extension = MIMETypeRegistry::preferredExtensionForMIMEType(response.mimeType());
        if (!extension.isEmpty()) name = makeString(name, '.', extension);
    }
    // Count the extension too, including one supplied by the MIME type.
    // Cut the base at a character boundary without re-encoding every prefix.
    auto encoded = name.utf8();
    if (encoded.length() <= longestName) return name;
    size_t dot = name.reverseFind('.');
    auto extension = dot != notFound && name.length() - dot <= 16 ? name.substring(dot) : String();
    size_t length = longestName - extension.utf8().length();
    while (length && (encoded.data()[length] & 0xc0) == 0x80) --length;
    while (length && (encoded.data()[length - 1] == ' ' || encoded.data()[length - 1] == '.'))
        --length;
    return makeString(String::fromUTF8(std::span<const char>(encoded.data(), length)), extension);
}

// The n-th name for a file: " (n)" before its extension.
String numbered(const String &name, unsigned n) {
    if (!n) return name;
    size_t dot = name.reverseFind('.');
    if (dot == notFound || !dot) return makeString(name, " ("_s, n, ')');
    return makeString(StringView(name).left(dot), " ("_s, n, ')', StringView(name).substring(dot));
}

String downloadPath(const String &name) { return makeString(downloadsFolder, '/', name); }

// WTF's fileExists goes through std::filesystem here, which SOS2's C library
// has not been tried with: a wrong "no" would replace a file.
bool exists(const String &path) { return !access(path.utf8().data(), F_OK); }

// A download: its file, written as its body arrives, and what brings the
// body. A load of its own is a ResourceHandle's: http and https through
// network.cpp, blob: through WebCore's blob registry. A network load
// it takes over is polled as the page's loads are, and a service worker's
// answer comes from workers/service_worker_fetches.cpp.
class Download final : public RefCounted<Download>, public ResourceHandleClient {
    WTF_DEPRECATED_MAKE_FAST_ALLOCATED(Download);

public:
    static Ref<Download> create(const URL &url, const String &suggestedName) {
        return adoptRef(*new Download(url, suggestedName));
    }

    // Names the file from the response and opens its part. False, the
    // failure told, when it cannot.
    bool begin(const ResourceResponse &response) {
        // Local resources can also return HTTP error pages.
        if (response.httpStatusCode() >= 400) {
            fail(makeString("the server answered "_s, response.httpStatusCode()));
            return false;
        }
        m_base = fileName(m_suggestedName, response, m_url);
        mkdir(downloadsFolder.characters(), 0700);
        // The first name free as a file and as a part (another download's).
        for (m_number = 0; m_number < 100; ++m_number) {
            if (exists(downloadPath(name()))) continue;
            auto part = makeString(downloadPath(name()), ".part"_s).utf8();
            m_file = open(part.data(), O_WRONLY | O_CREAT | O_EXCL, 0600);
            if (m_file >= 0) m_part = WTF::move(part);
            if (m_file >= 0 || errno != EEXIST) break;
        }
        if (m_file < 0) {
            fail("it cannot be saved"_s);
            return false;
        }
        // One that takes a while says so, once.
        RunLoop::mainSingleton().dispatchAfter(1_s, [download = Ref{*this}] {
            if (!download->m_ended) browserNotice(makeString("Downloading "_s, download->name()));
        });
        return true;
    }

    bool write(std::span<const uint8_t> bytes) {
        if (m_file < 0) return false;
        if (bytes.size() > fileLimit - m_written) {
            fail("larger than 32 MiB"_s);
            return false;
        }
        if (bytes.size() > m_room) {
            struct statvfs info;
            if (!statvfs("/data", &info)) {
                uint64_t total = uint64_t(info.f_blocks) * uint64_t(info.f_frsize);
                uint64_t free = uint64_t(info.f_bavail) * uint64_t(info.f_frsize);
                uint64_t reserve = total / 16;
                m_room = free > reserve ? free - reserve : 0;
            }
            if (bytes.size() > m_room) {
                fail("the storage is full"_s);
                return false;
            }
        }
        if (!writeAll(m_file, bytes)) {
            fail(errno == ENOSPC ? "the storage is full"_s : "it cannot be written"_s);
            return false;
        }
        m_room -= bytes.size();
        m_written += bytes.size();
        return true;
    }

    // The part becomes the file, claiming the destination name atomically so
    // concurrent downloads cannot overwrite each other.
    void finish() {
        if (m_file < 0) return;
        bool closed = !close(std::exchange(m_file, -1));
        bool placed = false;
        while (closed && m_number < 100) {
            auto dest = downloadPath(name()).utf8();
            int claim = open(dest.data(), O_WRONLY | O_CREAT | O_EXCL, 0600);
            if (claim < 0) {
                if (errno == EEXIST) {
                    ++m_number;
                    continue;
                }
                break;
            }
            close(claim);
            if (!rename(m_part.data(), dest.data())) {
                placed = true;
                break;
            }
            unlink(dest.data());
            break;
        }
        if (!placed) {
            fail("it cannot be saved"_s);
            return;
        }
        browserNotice(makeString("Downloaded "_s, name()));
        end();
    }

    void fail(const String &why) {
        if (m_ended) return;
        if (m_file >= 0) close(std::exchange(m_file, -1));
        if (!m_part.isNull()) unlink(m_part.data());
        // Before a response, what it would have been called.
        auto shown = m_base.isEmpty() ? fileName(m_suggestedName, {}, m_url) : m_base;
        browserNotice(makeString("Download failed: "_s, shown, " ("_s, why, ')'));
        end();
    }

    void load(const ResourceRequest &request) {
        m_handle = ResourceHandle::create(nullptr, request, this, false, false,
                                          ContentEncodingSniffingPolicy::Default, nullptr, false);
        if (!m_handle) fail("it cannot be loaded"_s);
    }

    // Its load ended, with an error or whole.
    void ended(const ResourceError &error) {
        if (error.isNull()) return finish();
        fail(error.localizedDescription().isEmpty() ? "the load failed"_s
                                                    : error.localizedDescription());
    }

    // A network load's transport, the rest of its body still to come.
    void follow(std::unique_ptr<HTTP::Fetch> &&transport) {
        m_transport = WTF::move(transport);
        m_poll.startRepeating(10_ms);
    }

private:
    Download(const URL &url, const String &suggestedName)
        : m_url(url), m_suggestedName(suggestedName), m_poll([this] { poll(); }) { }

    String name() const { return numbered(m_base, m_number); }

    // Lets go of its load and of itself, once the call it ends in returns.
    void end();

    void poll() {
        m_transport->poll();
        if (!m_transport->error().empty()) return fail(String::fromUTF8(m_transport->error()));
        auto data = m_transport->takeData();
        if (!data.empty() && !write(data)) return;
        if (m_transport->done()) finish();
    }

    // Redirects are followed, as WebCore's loads follow them, to the
    // addresses network.cpp's loads may reach.
    void willSendRequestAsync(ResourceHandle *, ResourceRequest &&request, ResourceResponse &&,
                              CompletionHandler<void(ResourceRequest &&)> &&completion) final {
        if (m_ended || ++m_redirects > maximumRedirects) {
            fail("too many redirects"_s);
            completion({});
            return;
        }
        if (m_url.protocolIs("https"_s) && !request.url().protocolIs("https"_s)) {
            fail("insecure redirect"_s);
            completion({});
            return;
        }
        if (!protocolHostAndPortAreEqual(m_url, request.url())) m_suggestedName = {};
        m_url = request.url();
        completion(WTF::move(request));
    }

    // A server's error page is no download.
    void didReceiveResponseAsync(ResourceHandle *, ResourceResponse &&response,
                                 CompletionHandler<void()> &&completion) final {
        begin(response);
        completion();
    }

    void didReceiveBuffer(ResourceHandle *, const FragmentedSharedBuffer &buffer, int) final {
        buffer.forEachSegment([&](std::span<const uint8_t> segment) {
            if (!m_ended) write(segment);
        });
    }

    void didFinishLoading(ResourceHandle *, const NetworkLoadMetrics &) final { finish(); }

    void didFail(ResourceHandle *, const ResourceError &error) final { ended(error); }

    // An address no load takes.
    void wasBlocked(ResourceHandle *) final { fail("the network refused it"_s); }

    void cannotShowURL(ResourceHandle *) final { fail("its address is not supported"_s); }

    URL m_url;                      // where the body comes from, after redirects
    String m_suggestedName, m_base; // the name it was given, and the one it has
    unsigned m_number = 0;          // m_base's " (n)"
    CString m_part;                 // the part's path, once open
    int m_file = -1;                // the part, while open
    uint64_t m_written = 0, m_room = 0;
    unsigned m_redirects = 0;
    bool m_ended = false;
    RefPtr<ResourceHandle> m_handle;
    std::unique_ptr<HTTP::Fetch> m_transport;
    Timer m_poll;
};

// The downloads under way, which keep themselves until they end.
Vector<Ref<Download>> &downloads() {
    static NeverDestroyed<Vector<Ref<Download>>> list;
    return list;
}

void Download::end() {
    m_ended = true;
    m_poll.stop();
    // No call reaches it again, from a load still going or one that ended.
    if (m_handle) {
        m_handle->clearClient();
        m_handle->cancel();
    }
    callOnMainRunLoop([download = Ref{*this}] {
        download->m_handle = nullptr;
        download->m_transport = nullptr;
        downloads().removeFirstMatching([&](auto &item) { return item.ptr() == download.ptr(); });
    });
}

// One whose body is all here.
void save(const URL &url, const String &suggestedName, const ResourceResponse &response,
          std::span<const uint8_t> body) {
    Ref download = Download::create(url, suggestedName);
    if (download->begin(response) && download->write(body)) download->finish();
}
}

void startDownload(const ResourceRequest &request, const String &suggestedName) {
    auto &url = request.url();
    if (url.protocolIsData()) {
        auto decoded = DataURLDecoder::decode(url);
        if (!decoded) {
            browserNotice("Download failed: the data: address is malformed"_s);
            return;
        }
        ResourceResponse response(URL(url), WTF::move(decoded->mimeType), decoded->data.size(),
                                  WTF::move(decoded->charset));
        save(url, suggestedName, response, decoded->data.span());
        return;
    }
    if (isLocalURL(url)) {
        ResourceResponse response;
        Vector<uint8_t> body;
        if (auto error = readLocalResource(request, response, body); !error.isNull()) {
            browserNotice(makeString("Download failed: "_s, error.localizedDescription()));
            return;
        }
        save(url, suggestedName, response, body.span());
        return;
    }
    // The request is a navigation's, its identity and cookie sites set
    // (FrameLoader::updateRequestAndAddExtraFields).
    Ref download = Download::create(url, suggestedName);
    downloads().append(download.copyRef());
    download->load(request);
}

void convertToDownload(DocumentLoader &loader, const ResourceRequest &request,
                       const ResourceResponse &response) {
    RefPtr mainLoader = loader.mainResourceLoader();
    RefPtr handle = mainLoader ? mainLoader->handle() : nullptr;
    std::unique_ptr<HTTP::Fetch> transport;
    std::vector<uint8_t> held;
    Ref download = Download::create(response.url(), {});
    if (mainLoader &&
        takeServiceWorkerFetch(
            *mainLoader, [download](auto &data) { return download->write(data.span()); },
            [download](auto &error) { download->ended(error); })) {
        download->begin(response);
        return;
    }
    if (!handle || !takeNetworkLoad(*handle, transport, held)) return startDownload(request, {});
    if (!download->begin(response) || !download->write(held)) return;
    if (!transport) return download->finish();
    downloads().append(download.copyRef());
    download->follow(WTF::move(transport));
}
}
