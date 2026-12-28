#include "src/core/SkBandBlitterSOS2.h"

#include "src/core/SkArenaAlloc.h"
#include "src/core/SkDrawTypes.h"

#include <algorithm>
#include <climits>

namespace {

// Below this many pixels, or rows, a draw is painted as it always was: choosing the other
// threads' blitters and handing out the bands would cost what the threads save.
constexpr int64_t kMinPixels = 8192;
constexpr int kMinRows = 8;

// A draw that after this many calls has painted fewer pixels a call than this is a thin one, a
// line across its bounds: writing its calls down costs more than its pixels, and the rest of it
// is painted as it always was.
constexpr size_t kThinCalls = 512;
constexpr int64_t kThinPixelsACall = 16;

}  // namespace

// The other threads' blitters, each in an arena of its own.
struct SkBandBlitter::Others {
    SkSTArenaAlloc<kSkBlitterContextSize> arenas[SkBands::kMaxThreads - 1];
};

bool SkBandBlitter::Worth(const SkIRect& bounds) {
    return bounds.height() >= kMinRows &&
           static_cast<int64_t>(bounds.width()) * bounds.height() >= kMinPixels &&
           SkBands::Threads() > 1 && !SkBands::Busy();
}

bool SkBandBlitter::Worth(const SkIRect& bounds, float pixels) {
    return pixels >= 2 * kMinPixels && Worth(bounds);
}

SkBandBlitter::SkBandBlitter(SkBlitter* first, const SkIRect& bounds, Make make, void* context)
        : fFirst(first), fMake(make), fMakeContext(context), fTop(bounds.top()) {
    // Some six bands a thread, of 4 to 32 rows: threads take them as they come free, so that
    // rows that take longer do not hold up the rest.
    int rows = bounds.height() / (SkBands::Threads() * 6);
    fShift = 2;
    while (fShift < 5 && (2 << fShift) <= rows) {
        ++fShift;
    }
    fBands = bounds.isEmpty() ? 1 : ((bounds.height() - 1) >> fShift) + 1;
    fHead.assign(fBands, -1);
    fTail.assign(fBands, -1);
    fCalls.reserve(256);
    fPainters[0].blitter = first;
}

SkBandBlitter::~SkBandBlitter() { this->paint(); }

int SkBandBlitter::band(int y) const {
    return std::clamp((y - fTop) >> fShift, 0, fBands - 1);
}

int SkBandBlitter::bandEnd(int y) const {
    int band = this->band(y);
    return band == fBands - 1 ? INT_MAX : fTop + ((band + 1) << fShift);
}

bool SkBandBlitter::direct() {
    if (!fDirect && fCalls.size() >= kThinCalls &&
        fPixels < static_cast<int64_t>(kThinCalls) * kThinPixelsACall) {
        this->paint();
        fDirect = true;
    }
    return fDirect;
}

// The call is written where it is kept, a field at a time.
SkBandBlitter::Call& SkBandBlitter::add(Kind kind, int x, int y, int width, int height) {
    int band = this->band(y);
    int32_t index = static_cast<int32_t>(fCalls.size());
    if (fTail[band] < 0) {
        fHead[band] = index;
    } else {
        fCalls[fTail[band]].next = index;
    }
    fTail[band] = index;
    fPixels += static_cast<int64_t>(width) * height;
    Call& call = fCalls.emplace_back();
    call.x = x;
    call.y = y;
    call.width = width;
    call.height = height;
    call.next = -1;
    call.kind = kind;
    return call;
}

// A call on several rows becomes one for each band they are in.
void SkBandBlitter::addRows(Kind kind, int x, int y, int width, int height, unsigned a0,
                            unsigned a1) {
    while (height > 0) {
        int end = this->bandEnd(y);
        int rows = end == INT_MAX ? height : std::min(height, end - y);
        Call& call = this->add(kind, x, y, width, rows);
        call.a0 = static_cast<uint8_t>(a0);
        call.a1 = static_cast<uint8_t>(a1);
        y += rows;
        height -= rows;
    }
}

void SkBandBlitter::blitH(int x, int y, int width) {
    if (this->direct()) {
        fFirst->blitH(x, y, width);
        return;
    }
    this->add(kH, x, y, width, 1);
}

void SkBandBlitter::blitAntiH(int x, int y, const SkAlpha antialias[], const int16_t runs[]) {
    if (this->direct()) {
        fFirst->blitAntiH(x, y, antialias, runs);
        return;
    }
    // Only the first alpha of each run means anything: those are kept, and the row's arrays made
    // again from them for the thread that paints it.
    uint32_t first = static_cast<uint32_t>(fRunCounts.size());
    int width = 0;
    for (int count = *runs; count > 0; count = *runs) {
        fRunCounts.push_back(static_cast<int16_t>(count));
        fRunAlphas.push_back(*antialias);
        runs += count;
        antialias += count;
        width += count;
    }
    if (!width) {
        return;
    }
    fWidest = std::max(fWidest, width);
    Call& call = this->add(kAntiH, x, y, width, 1);
    call.runs = first;
    call.count = static_cast<uint32_t>(fRunCounts.size()) - first;
}

void SkBandBlitter::blitV(int x, int y, int height, SkAlpha alpha) {
    if (this->direct()) {
        fFirst->blitV(x, y, height, alpha);
        return;
    }
    this->addRows(kV, x, y, 1, height, alpha);
}

void SkBandBlitter::blitRect(int x, int y, int width, int height) {
    if (this->direct()) {
        fFirst->blitRect(x, y, width, height);
        return;
    }
    this->addRows(kRect, x, y, width, height);
}

void SkBandBlitter::blitAntiRect(int x, int y, int width, int height, SkAlpha leftAlpha,
                                 SkAlpha rightAlpha) {
    if (this->direct()) {
        fFirst->blitAntiRect(x, y, width, height, leftAlpha, rightAlpha);
        return;
    }
    this->addRows(kAntiRect, x, y, width, height, leftAlpha, rightAlpha);
}

void SkBandBlitter::blitAntiH2(int x, int y, U8CPU a0, U8CPU a1) {
    if (this->direct()) {
        fFirst->blitAntiH2(x, y, a0, a1);
        return;
    }
    Call& call = this->add(kAntiH2, x, y, 2, 1);
    call.a0 = static_cast<uint8_t>(a0);
    call.a1 = static_cast<uint8_t>(a1);
}

void SkBandBlitter::blitMask(const SkMask& mask, const SkIRect& clip) {
    // The mask is its caller's, and may not outlast the call.
    this->paint();
    fFirst->blitMask(mask, clip);
}

namespace {
thread_local const SkBandRowsBlitter* gRows = nullptr;
}  // namespace

SkBandRowsBlitter::SkBandRowsBlitter(SkBlitter* blitter, int top, int bottom)
        : fBlitter(blitter), fTop(top), fBottom(bottom), fOuter(gRows) {
    gRows = this;
}

SkBandRowsBlitter::~SkBandRowsBlitter() { gRows = fOuter; }

void SkBandRowsBlitter::Rows(int* top, int* bottom) {
    *top = INT_MIN;
    *bottom = INT_MAX;
    for (const SkBandRowsBlitter* rows = gRows; rows; rows = rows->fOuter) {
        *top = std::max(*top, rows->fTop);
        *bottom = std::min(*bottom, rows->fBottom);
    }
}

bool SkBandRowsBlitter::cut(int* y, int* height) const {
    int top = std::max(*y, fTop);
    int bottom = std::min(*y + *height, fBottom);
    *y = top;
    *height = bottom - top;
    return bottom > top;
}

void SkBandRowsBlitter::blitH(int x, int y, int width) {
    if (this->has(y)) {
        fBlitter->blitH(x, y, width);
    }
}

void SkBandRowsBlitter::blitAntiH(int x, int y, const SkAlpha antialias[], const int16_t runs[]) {
    if (this->has(y)) {
        fBlitter->blitAntiH(x, y, antialias, runs);
    }
}

void SkBandRowsBlitter::blitV(int x, int y, int height, SkAlpha alpha) {
    if (this->cut(&y, &height)) {
        fBlitter->blitV(x, y, height, alpha);
    }
}

void SkBandRowsBlitter::blitRect(int x, int y, int width, int height) {
    if (this->cut(&y, &height)) {
        fBlitter->blitRect(x, y, width, height);
    }
}

void SkBandRowsBlitter::blitAntiRect(int x, int y, int width, int height, SkAlpha leftAlpha,
                                     SkAlpha rightAlpha) {
    if (this->cut(&y, &height)) {
        fBlitter->blitAntiRect(x, y, width, height, leftAlpha, rightAlpha);
    }
}

void SkBandRowsBlitter::blitMask(const SkMask& mask, const SkIRect& clip) {
    SkIRect rows = clip;
    rows.fTop = std::max(rows.fTop, fTop);
    rows.fBottom = std::min(rows.fBottom, fBottom);
    if (!rows.isEmpty()) {
        fBlitter->blitMask(mask, rows);
    }
}

void SkBandRowsBlitter::blitAntiH2(int x, int y, U8CPU a0, U8CPU a1) {
    if (this->has(y)) {
        fBlitter->blitAntiH2(x, y, a0, a1);
    }
}

bool SkBandBlitter::makePainters() {
    int threads = SkBands::Threads();
    if (!fOthers) {
        fOthers.reset(new Others);  // not make_unique, which would clear the arenas first
        for (int thread = 1; thread < threads; ++thread) {
            fPainters[thread].blitter = fMake(fMakeContext, &fOthers->arenas[thread - 1]);
        }
    }
    for (int thread = 0; thread < threads; ++thread) {
        Painter& painter = fPainters[thread];
        if (!painter.blitter) {
            return false;
        }
        painter.reserve(fWidest);
    }
    return true;
}

void SkBandBlitter::paint() {
    if (fCalls.empty()) {
        return;
    }
    bool painted = false;
    if (fPixels >= kMinPixels && this->makePainters()) {
        painted = SkBands::Run(
                fBands,
                [](void* self, int band, int thread) {
                    static_cast<SkBandBlitter*>(self)->paintBand(band, thread);
                },
                this);
    }
    if (!painted) {
        fPainters[0].reserve(fWidest);
        for (int band = 0; band < fBands; ++band) {
            this->paintBand(band, 0);
        }
    }
    fCalls.clear();
    fRunCounts.clear();
    fRunAlphas.clear();
    std::fill(fHead.begin(), fHead.end(), -1);
    std::fill(fTail.begin(), fTail.end(), -1);
    fWidest = 0;
    fPixels = 0;
}

void SkBandBlitter::paintBand(int band, int thread) {
    Painter& painter = fPainters[thread];
    SkBlitter* blitter = painter.blitter;
    for (int32_t index = fHead[band]; index >= 0; index = fCalls[index].next) {
        const Call& call = fCalls[index];
        switch (call.kind) {
            case kH:
                blitter->blitH(call.x, call.y, call.width);
                break;
            case kAntiH: {
                int16_t* runs = painter.runs.data();
                SkAlpha* alphas = painter.alphas.data();
                int at = 0;
                for (uint32_t run = call.runs, end = call.runs + call.count; run < end; ++run) {
                    runs[at] = fRunCounts[run];
                    alphas[at] = fRunAlphas[run];
                    at += fRunCounts[run];
                }
                runs[at] = 0;
                blitter->blitAntiH(call.x, call.y, alphas, runs);
                break;
            }
            case kV:
                blitter->blitV(call.x, call.y, call.height, call.a0);
                break;
            case kRect:
                blitter->blitRect(call.x, call.y, call.width, call.height);
                break;
            case kAntiRect:
                blitter->blitAntiRect(call.x, call.y, call.width, call.height, call.a0, call.a1);
                break;
            case kAntiH2:
                blitter->blitAntiH2(call.x, call.y, call.a0, call.a1);
                break;
        }
    }
}
