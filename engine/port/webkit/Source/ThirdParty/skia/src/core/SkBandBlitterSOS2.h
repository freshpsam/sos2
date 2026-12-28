#ifndef SkBandBlitterSOS2_DEFINED
#define SkBandBlitterSOS2_DEFINED

#include "include/core/SkRect.h"
#include "include/private/SkBandsSOS2.h"
#include "src/core/SkBlitter.h"

#include <cstdint>
#include <memory>
#include <vector>

class SkArenaAlloc;

// SOS2: a blitter that paints a large fill's rows on the process's CPUs (SkBandsSOS2.h).
// The scan converter runs on the calling thread as ever, and what it asks for is written down
// here, row by row. paint() hands the rows out in bands, and each thread paints its bands with a
// blitter of its own, chosen as the draw's was. A pixel gets what it would have got: one thread
// paints its row, by the same calls in the same order.
class SkBandBlitter final : public SkBlitter {
public:
    // Whether a draw that covers at most `bounds` is large enough to gain by it. `pixels`, where
    // given, is how many of them it is expected to paint: an outline's are few.
    static bool Worth(const SkIRect& bounds);
    static bool Worth(const SkIRect& bounds, float pixels);

    using Make = SkBlitter* (*)(void* context, SkArenaAlloc*);

    // `first` paints on the calling thread, and make(context, arena) gives the blitter for
    // another, in an arena that lasts as long as this does. The draw's rows lie in `bounds`.
    SkBandBlitter(SkBlitter* first, const SkIRect& bounds, Make, void* context);
    ~SkBandBlitter() override;

    // Paints what was asked for so far.
    void paint();

    void blitH(int x, int y, int width) override;
    void blitAntiH(int x, int y, const SkAlpha antialias[], const int16_t runs[]) override;
    void blitV(int x, int y, int height, SkAlpha alpha) override;
    void blitRect(int x, int y, int width, int height) override;
    void blitAntiRect(int x, int y, int width, int height, SkAlpha leftAlpha,
                      SkAlpha rightAlpha) override;
    void blitMask(const SkMask&, const SkIRect& clip) override;
    void blitAntiH2(int x, int y, U8CPU a0, U8CPU a1) override;
    int requestRowsPreserved() const override { return fFirst->requestRowsPreserved(); }

private:
    enum Kind : uint8_t { kH, kAntiH, kV, kRect, kAntiRect, kAntiH2 };

    // One call, on the rows of one band.
    struct Call {
        int32_t x;
        int32_t y;
        int32_t width;
        int32_t height;
        uint32_t runs;   // kAntiH: its first run in fRunCounts and fRunAlphas,
        uint32_t count;  // and how many
        int32_t next;    // the band's next call, or -1
        Kind kind;
        uint8_t a0;
        uint8_t a1;
    };

    // What a thread paints with.
    struct Painter {
        SkBlitter* blitter = nullptr;
        std::vector<int16_t> runs;
        std::vector<SkAlpha> alphas;

        // Room for a row of runs that many pixels wide, and the end mark.
        void reserve(int widest) {
            if (static_cast<int>(runs.size()) < widest + 1) {
                runs.resize(widest + 1);
                alphas.resize(widest + 1);
            }
        }
    };
    struct Others;

    int band(int y) const;
    // The first row past the band that y is in.
    int bandEnd(int y) const;
    // Whether calls go straight to the first blitter, as they do once a draw has proved thin.
    bool direct();
    Call& add(Kind, int x, int y, int width, int height);
    void addRows(Kind, int x, int y, int width, int height, unsigned a0 = 0, unsigned a1 = 0);
    bool makePainters();
    void paintBand(int band, int thread);

    SkBlitter* const fFirst;
    const Make fMake;
    void* const fMakeContext;
    int fTop;
    int fShift;
    int fBands;
    std::vector<int32_t> fHead;
    std::vector<int32_t> fTail;
    std::vector<Call> fCalls;
    std::vector<int16_t> fRunCounts;
    std::vector<SkAlpha> fRunAlphas;
    int fWidest = 0;
    int64_t fPixels = 0;
    bool fDirect = false;
    Painter fPainters[SkBands::kMaxThreads];
    std::unique_ptr<Others> fOthers;
};

// SOS2: one band of a draw whose scan conversion is shared out with its pixels (SkDraw.cpp). Each
// thread runs the scan converter over the whole draw with one of these over its blitter, which
// lets through what falls on rows [top, bottom), each call as it came, and nothing else: a row's
// pixels get what the whole draw gives them, whatever the converter does about the other rows.
// While one lives the thread's converter may ask which rows are wanted (Rows) and leave out the
// work of the rest.
class SkBandRowsBlitter final : public SkBlitter {
public:
    SkBandRowsBlitter(SkBlitter* blitter, int top, int bottom);
    ~SkBandRowsBlitter() override;

    // The rows the calling thread's draw is wanted on: every row, unless one of these lives.
    static void Rows(int* top, int* bottom);

    void blitH(int x, int y, int width) override;
    void blitAntiH(int x, int y, const SkAlpha antialias[], const int16_t runs[]) override;
    void blitV(int x, int y, int height, SkAlpha alpha) override;
    void blitRect(int x, int y, int width, int height) override;
    void blitAntiRect(int x, int y, int width, int height, SkAlpha leftAlpha,
                      SkAlpha rightAlpha) override;
    void blitMask(const SkMask&, const SkIRect& clip) override;
    void blitAntiH2(int x, int y, U8CPU a0, U8CPU a1) override;
    int requestRowsPreserved() const override { return fBlitter->requestRowsPreserved(); }
    void* allocBlitMemory(size_t size) override { return fBlitter->allocBlitMemory(size); }

private:
    bool has(int y) const { return y >= fTop && y < fBottom; }
    // The part of rows [y, y + height) that is wanted, if any.
    bool cut(int* y, int* height) const;

    SkBlitter* const fBlitter;
    const int fTop;
    const int fBottom;
    const SkBandRowsBlitter* const fOuter;
};

#endif
