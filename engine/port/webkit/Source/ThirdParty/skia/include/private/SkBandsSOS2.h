#ifndef SkBandsSOS2_DEFINED
#define SkBandsSOS2_DEFINED

#include "include/private/SkAPI.h"

// SOS2: the rows of one large draw, painted on the CPUs the process has, four at most. A page is
// painted on its main thread, and on a phone the other CPUs stood idle while it was.
namespace SkBands {

// The most threads that paint one draw, the calling one among them.
inline constexpr int kMaxThreads = 4;

// How many threads Run() paints with, the calling one among them: 1 where the process has one
// CPU, or the threads could not be made.
SK_API int Threads();

// Calls run(context, band, thread) once for every band in [0, bands): on the calling thread,
// which is thread 0, and on the pool's, 1 to Threads() - 1. A thread takes the next band as it
// comes free, and no two calls at once have the same thread. Returns when all have returned; or
// false, having called nothing, when another thread's draw has the pool.
SK_API bool Run(int bands, void (*run)(void* context, int band, int thread), void* context);

// Whether a Run() is under way, this thread's or another's: one called now would do nothing. A
// draw made inside a band asks, and stays whole.
SK_API bool Busy();

}  // namespace SkBands

#endif
