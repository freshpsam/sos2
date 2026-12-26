#include "config.h"
#include "ThreadBudgetSOS2.h"

#include "BackForwardCache.h"
#include "GarbageCollectionController.h"
#include "WorkerThread.h"
#include <atomic>
#include <wtf/Assertions.h>
#include <wtf/MainThread.h>
#include <wtf/RunLoop.h>
// Last: the native ABI header defines generic macros (USER_FILE_READ, SYS_*).
#include <user_abi.h>

namespace WebCore {

// The rest is the engine's own: about 20 markers and compilers on eight CPUs,
// six that always run, and those of storage, image decoding and audio graphs.
static constexpr unsigned budget = USER_THREAD_MAX - 36;
// Workers leave media 16 of it, for a page that never ends its workers to play.
static constexpr unsigned workersShare = budget - 16;
// Media take less: the pictures of more files than this fill an ARM32 page.
static constexpr unsigned mediaShare = 76;
// Extra decoder threads end here: the next players need some.
static constexpr unsigned extraShare = 46;

static std::atomic<unsigned> mediaThreads;

static unsigned workersThreads(unsigned workers)
{
    return 2 * workers;
}

// Without room, drops the page kept for Back, with its workers and media, and
// collects garbage: what the page let go of then ends. Those that wait ask ten
// times a second, maybe for as long as the page is open: each time in a row
// that made no room doubles the pause before the next.
static bool orCollect(bool room)
{
    static std::atomic<unsigned> pause { 2 }; // seconds
    static std::atomic<bool> paused;
    if (room)
        pause = 2;
    else if (!paused.exchange(true)) {
        callOnMainThread([] {
            BackForwardCache::singleton().pruneToSizeNow(0, PruningReason::None);
            GarbageCollectionController::singleton().garbageCollectOnNextRunLoop();
            unsigned seconds = pause;
            pause = std::min(seconds * 2, 60u);
            RunLoop::mainSingleton().dispatchAfter(Seconds(seconds), [] { paused = false; });
        });
    }
    return room;
}

bool hasThreadsForWorker()
{
    unsigned threads = workersThreads(WorkerThread::workerThreadCount() + 1);
    return orCollect(threads <= workersShare && mediaThreads + threads <= budget);
}

static bool hasThreadsForMedia(unsigned threads, unsigned share = mediaShare)
{
    return threads <= share && threads + workersThreads(WorkerThread::workerThreadCount()) <= budget;
}

bool MediaThreadsSOS2::areFew()
{
    return !hasThreadsForMedia(mediaThreads + 8);
}

std::optional<MediaThreadsSOS2> MediaThreadsSOS2::take(unsigned count, Use use)
{
    unsigned held = mediaThreads;
    do {
        if (use == Use::Extra ? !hasThreadsForMedia(held + count, extraShare) : !orCollect(hasThreadsForMedia(held + count)))
            return std::nullopt;
    } while (!mediaThreads.compare_exchange_weak(held, held + count));
    return MediaThreadsSOS2 { count };
}

MediaThreadsSOS2::~MediaThreadsSOS2()
{
    mediaThreads -= m_count;
}

MediaThreadsSOS2 MediaThreadsSOS2::takeOne()
{
    RELEASE_ASSERT(m_count);
    --m_count;
    return MediaThreadsSOS2 { 1 };
}

} // namespace WebCore
