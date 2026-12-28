#include "include/private/SkBandsSOS2.h"

#include "include/private/SkSemaphore.h"

#include <atomic>
#include <cstdint>
#include <pthread.h>
#include <sched.h>
#include <time.h>
#include <unistd.h>

namespace {

// A pool thread without a draw looks for the next one this long before it sleeps: a frame's draws
// follow each other within microseconds, and waking a thread costs more than that.
constexpr uint64_t kIdleMicroseconds = 200;
#if defined(__i386__) || defined(__x86_64__)
constexpr int kLooksBetweenClockReads = 32;
#else
constexpr int kLooksBetweenClockReads = 512;
#endif

// One Run(): its bands, taken in order by whichever thread is free.
struct Job {
    void (*run)(void*, int, int);
    void* context;
    int bands;
    std::atomic<int> next{0};
};

struct Pool {
    int threads = 1;
    std::atomic<bool> taken{false};
    // The job that Run() has up lives on its caller's stack. A pool thread counts itself in
    // `users` before it reads `job`, and Run() takes the job down before it waits for `users` to
    // reach 0: no pool thread touches a job whose Run() has returned.
    std::atomic<Job*> job{nullptr};
    std::atomic<int> users{0};
    std::atomic<int> sleepers{0};
    SkSemaphore wake;
};

struct Start {
    Pool* pool;
    int thread;
};

inline void Pause() {
#if defined(__i386__) || defined(__x86_64__)
    __builtin_ia32_pause();
#elif defined(__arm__) || defined(__aarch64__)
    __asm__ __volatile__("yield");
#endif
}

uint64_t Microseconds() {
    timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return static_cast<uint64_t>(now.tv_sec) * 1000000 + now.tv_nsec / 1000;
}

void Work(Job& job, int thread) {
    while (job.next.load(std::memory_order_relaxed) < job.bands) {
        int band = job.next.fetch_add(1, std::memory_order_relaxed);
        if (band >= job.bands) {
            break;
        }
        job.run(job.context, band, thread);
    }
}

void* ThreadMain(void* argument) {
    Start start = *static_cast<Start*>(argument);
    delete static_cast<Start*>(argument);
    Pool& pool = *start.pool;
    uint64_t idleSince = 0;
    int looks = 0;
    for (;;) {
        if (pool.job.load(std::memory_order_acquire)) {
            pool.users.fetch_add(1);
            if (Job* job = pool.job.load()) {
                Work(*job, start.thread);
            }
            pool.users.fetch_sub(1);
            idleSince = 0;
            looks = 0;
            Pause();
            continue;
        }
        Pause();
        if (++looks < kLooksBetweenClockReads) {
            continue;
        }
        looks = 0;
        uint64_t now = Microseconds();
        if (!idleSince) {
            idleSince = now;
        }
        if (now - idleSince < kIdleMicroseconds) {
            continue;
        }
        // Run() wakes the sleepers it sees after putting its job up: a thread that is counted
        // here too late for that sees the job, and does not wait.
        pool.sleepers.fetch_add(1);
        if (!pool.job.load()) {
            pool.wake.wait();
        }
        pool.sleepers.fetch_sub(1);
        idleSince = 0;
    }
    return nullptr;
}

Pool* MakePool() {
    auto* pool = new Pool;
    long cpus = sysconf(_SC_NPROCESSORS_ONLN);
    int wanted = cpus < SkBands::kMaxThreads ? static_cast<int>(cpus) : SkBands::kMaxThreads;
    for (int thread = 1; thread < wanted; ++thread) {
        auto* start = new Start{pool, thread};
        pthread_t id;
        if (pthread_create(&id, nullptr, ThreadMain, start)) {
            delete start;
            break;
        }
        pthread_detach(id);
        pool->threads = thread + 1;
    }
    return pool;
}

Pool& ThePool() {
    static Pool* pool = MakePool();
    return *pool;
}

}  // namespace

namespace SkBands {

int Threads() { return ThePool().threads; }

bool Busy() { return ThePool().taken.load(std::memory_order_relaxed); }

bool Run(int bands, void (*run)(void* context, int band, int thread), void* context) {
    Pool& pool = ThePool();
    if (pool.taken.exchange(true, std::memory_order_acquire)) {
        return false;
    }
    Job job{run, context, bands};
    pool.job.store(&job);
    if (int sleepers = pool.sleepers.load()) {
        pool.wake.signal(sleepers);
    }
    Work(job, 0);
    pool.job.store(nullptr);
    // Every band is taken; those that pool threads took may not be painted yet.
    for (int looks = 0; pool.users.load(); ++looks) {
        if (looks < 4096) {
            Pause();
        } else {
            sched_yield();
        }
    }
    pool.taken.store(false, std::memory_order_release);
    return true;
}

}  // namespace SkBands
