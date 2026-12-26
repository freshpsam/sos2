#pragma once

#include <optional>
#include <utility>
#include <wtf/Noncopyable.h>

namespace WebCore {

// A page's process has 256 threads (USER_THREAD_MAX), and WebKit ends it when
// one does not start. A page may ask for any number of workers, media players
// and audio contexts: these share a budget, which leaves room for the threads
// the engine starts by itself, and wait or fail once it is spent.

// Whether a dedicated or shared worker may start: its thread and its
// collector's. Until then its script counts as loading.
bool hasThreadsForWorker();

// Threads of media players and audio contexts, held until each ends.
class MediaThreadsSOS2 {
    WTF_MAKE_NONCOPYABLE(MediaThreadsSOS2);
public:
    // All of count or none. Extra ones only make decoding faster: they leave
    // some of media's share for the next players.
    enum class Use : bool { Needed, Extra };
    static std::optional<MediaThreadsSOS2> take(unsigned count, Use = Use::Needed);
    // The next players may lack needed ones: extra ones should come back.
    static bool areFew();

    MediaThreadsSOS2() = default;
    MediaThreadsSOS2(MediaThreadsSOS2&& other)
        : m_count(std::exchange(other.m_count, 0))
    {
    }
    MediaThreadsSOS2& operator=(MediaThreadsSOS2&& other)
    {
        std::swap(m_count, other.m_count);
        return *this;
    }
    ~MediaThreadsSOS2();

    // One of them, for the thread that starts.
    MediaThreadsSOS2 takeOne();

private:
    explicit MediaThreadsSOS2(unsigned count)
        : m_count(count)
    {
    }

    unsigned m_count { 0 };
};

} // namespace WebCore
