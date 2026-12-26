#include "bundle.h"
#include "layout.h"
#include "memory.h"
#include "board.h"
#include "platform.h"
#include "system/sha256.h"
#include "LzmaDec.h"
#if defined(__x86_64__) || defined(__i386__)
/* The caches are on from the start. */
#define arm_boot_cache_begin(...) true
#define arm_boot_cache_end() ((void)0)
#else
#include "arm/arm.h"
#endif

static uint32_t crc32(const unsigned char *p, size_t length, enum boot_phase phase) {
    uint32_t crc = 0;
    for (size_t at = 0, n; at < length; at += n) {
        n = length - at < 4096 ? length - at : 4096;
        crc = crc32_ieee_update(crc, p + at, n);
        boot_progress_report(phase, (uint32_t)(at + n), (uint32_t)length);
    }
    return crc;
}

/* The LZMA properties byte (lc, lp, pb) sits in the header's eighth word.
 * Only lc+lp <= 3 is accepted, so the probability table has a fixed size. */
static bool properties_supported(uint32_t value) {
    if (value >= 9 * 5 * 5) return false;
    unsigned lc = value % 9, lp = value / 9 % 5;
    return lc + lp <= 3;
}

/* The branch filters: known ones over whole instructions inside the output,
 * in order and apart, then unused ones, zero. */
static bool filters_supported(const unsigned char *p, uint32_t expanded) {
    uint32_t end = 0;
    bool unused = false;
    for (unsigned i = 0; i < BOOT_BUNDLE_FILTERS; ++i) {
        const unsigned char *f = p + 32 + 12 * i;
        uint32_t filter = le32(f), start = le32(f + 4), length = le32(f + 8);
        uint32_t align = filter == BOOT_BUNDLE_FILTER_THUMB ? 2 : 4;
        if (filter == BOOT_BUNDLE_FILTER_NONE) {
            if (start || length) return false;
            unused = true;
        } else if (unused || filter > BOOT_BUNDLE_FILTER_THUMB || !length || start % align ||
                   length % align || start < end || start > expanded || length > expanded - start) {
            return false;
        } else {
            end = start + length;
        }
    }
    return true;
}

static bool header(const unsigned char *p, size_t size) {
    return boot_bundle_header(p, size) && le32(p + 16) >= 16 && le32(p + 16) <= BOOT_BUNDLE_LIMIT &&
           properties_supported(le32(p + 28)) && filters_supported(p, le32(p + 16));
}

/* Filtering continues the loading phase: after the LZMA stream's output,
 * every filtered byte counts once more. */
static uint32_t load_done, load_total;

static uint32_t filtering(uint32_t i) {
    boot_progress_report(BOOT_LOAD_ENGINE, load_done + i, load_total);
    return i + 65536;
}

/* xz's ARM64 branch filter (liblzma/simple/arm64.c), decoding: each BL's and
 * ADRP's absolute target, from the word's position in the output, made
 * relative again. */
static void arm64_branches(unsigned char *p, uint32_t length, uint32_t position) {
    for (uint32_t i = 0, report = 0; i < length; i += 4) {
        if (i >= report) report = filtering(i);
        uint32_t pc = position + i, instruction = le32(p + i);
        if (instruction >> 26 == 0x25) {
            instruction = 0x94000000u | ((instruction - (pc >> 2)) & 0x03ffffffu);
        } else if ((instruction & 0x9f000000u) == 0x90000000u) {
            uint32_t source = (instruction >> 29 & 3) | (instruction >> 3 & 0x001ffffcu);
            if ((source + 0x00020000u) & 0x001c0000u) continue;
            uint32_t target = source - (pc >> 12);
            instruction = (instruction & 0x9000001fu) | (target & 3) << 29 |
                          (target & 0x0003fffcu) << 3 |
                          ((0u - (target & 0x00020000u)) & 0x00e00000u);
        } else continue;
        put32(p + i, instruction);
    }
}

/* ARM's B and BL with the always condition, and BLX, decoding as for ARM64:
 * B's and BL's targets count words, BLX's, a Thumb function's, halfwords,
 * with its H bit the lowest. */
static void arm_branches(unsigned char *p, uint32_t length, uint32_t position) {
    for (uint32_t i = 0, report = 0; i < length; i += 4) {
        if (i >= report) report = filtering(i);
        uint32_t pc = position + i + 8, instruction = le32(p + i), top = instruction >> 24;
        if (top == 0xea || top == 0xeb) {
            instruction = top << 24 | ((instruction - (pc >> 2)) & 0x00ffffffu);
        } else if (top == 0xfa || top == 0xfb) {
            uint32_t target = ((instruction & 0x00ffffffu) << 1 | (top & 1)) - (pc >> 1);
            instruction = (0xfau | (target & 1)) << 24 | (target >> 1 & 0x00ffffffu);
        } else continue;
        put32(p + i, instruction);
    }
}

/* Thumb-2's BL, BLX and B.W, decoding as for ARM, found by walking the
 * instructions: a halfword from 0xe800 up starts a 32-bit one. Their 24-bit
 * fields hold the target in halfwords, with S, J1 and J2 as its top bits;
 * BLX's counts from the word-aligned PC, as the instruction does. Decoding
 * sees the instructions the packager saw: filtering keeps the bits read. */
static void thumb_branches(unsigned char *p, uint32_t length, uint32_t position) {
    for (uint32_t i = 0, report = 0; i + 4 <= length;) {
        if (i >= report) report = filtering(i);
        uint32_t first = le16(p + i), second = le16(p + i + 2), kind = second & 0xd000;
        if ((first & 0xf800) != 0xf000 ||
            (kind != 0xd000 && kind != 0x9000 && (second & 0xd001) != 0xc000)) {
            i += first >= 0xe800 ? 4 : 2;
            continue;
        }
        uint32_t pc = position + i + 4;
        if (kind == 0xc000) pc &= ~3u;
        uint32_t target = (first & 0x7ff) << 13 | (second & 0x2000) >> 1 | (second & 0xfff);
        uint32_t offset = (target - (pc >> 1)) & 0x00ffffffu, s = offset >> 23;
        first = (first & 0xf800) | s << 10 | (offset >> 11 & 0x3ff);
        second = (second & 0xd000) | ((offset >> 22 ^ s ^ 1) & 1) << 13 |
                 ((offset >> 21 ^ s ^ 1) & 1) << 11 | (offset & 0x7ff);
        put32(p + i, first | second << 16);
        i += 4;
    }
}

/* The bytes the branch filters cover: at most the output, as they are apart. */
static uint32_t filtered(const unsigned char *p) {
    uint32_t total = 0;
    for (unsigned i = 0; i < BOOT_BUNDLE_FILTERS; ++i) total += le32(p + 40 + 12 * i);
    return total;
}

static void unfilter(const unsigned char *p, unsigned char *out) {
    for (unsigned i = 0; i < BOOT_BUNDLE_FILTERS; ++i) {
        const unsigned char *f = p + 32 + 12 * i;
        uint32_t filter = le32(f), start = le32(f + 4), length = le32(f + 8);
        if (filter == BOOT_BUNDLE_FILTER_ARM64) arm64_branches(out + start, length, start);
        else if (filter == BOOT_BUNDLE_FILTER_ARM) arm_branches(out + start, length, start);
        else if (filter == BOOT_BUNDLE_FILTER_THUMB) thumb_branches(out + start, length, start);
        load_done += length;
    }
}

/* LzmaDec allocates nothing but its probability table: 1984 base entries
 * plus 0x300 << (lc+lp) literal entries (LzmaProps_GetNumProbs). */
static uint32_t probabilities[(1984u + (0x300u << 3)) * sizeof(CLzmaProb) / sizeof(uint32_t)];

static void *probability_table(ISzAllocPtr, size_t size) {
    return size <= sizeof(probabilities) ? probabilities : 0;
}

static void keep_probabilities(ISzAllocPtr, void *) {
}

static const ISzAlloc probability_allocator = {probability_table, keep_probabilities};

/* One raw LZMA stream with an end marker, decoded straight into the output,
 * which is also the dictionary: it never wraps. Steps of 64 KiB report
 * progress, so polled power and touch controls stay alive meanwhile. */
static bool boot_bundle_decode(const void *source, size_t size, void *out, size_t capacity) {
    const unsigned char *p = source;
    if (!p || !out || !header(p, size) || le32(p + 16) > capacity) return false;
    size_t in = le32(p + 12), expanded = le32(p + 16);
    boot_progress_report(BOOT_CHECK_ENGINE, 0, (uint32_t)in);
    if (crc32(p + BOOT_BUNDLE_HEADER, in, BOOT_CHECK_ENGINE) != le32(p + 20)) return false;
    /* A dictionary as large as the output admits every distance the encoder used. */
    const Byte properties[LZMA_PROPS_SIZE] = {(Byte)le32(p + 28), (Byte)expanded,
                                              (Byte)(expanded >> 8), (Byte)(expanded >> 16),
                                              (Byte)(expanded >> 24)};
    CLzmaDec state;
    LzmaDec_CONSTRUCT(&state) if (LzmaDec_AllocateProbs(&state, properties, LZMA_PROPS_SIZE,
                                                        &probability_allocator) !=
                                  SZ_OK) return false;
    state.dic = out;
    state.dicBufSize = expanded;
    LzmaDec_Init(&state);
    const Byte *stream = p + BOOT_BUNDLE_HEADER;
    size_t consumed = 0;
    ELzmaStatus status = LZMA_STATUS_NOT_SPECIFIED;
    load_done = (uint32_t)expanded;
    load_total = load_done + filtered(p);
    boot_progress_report(BOOT_LOAD_ENGINE, 0, load_total);
    while (state.dicPos < expanded) {
        size_t before = state.dicPos, limit = expanded - before > 65536 ? before + 65536 : expanded;
        SizeT chunk = in - consumed;
        if (LzmaDec_DecodeToDic(&state, limit, stream + consumed, &chunk, LZMA_FINISH_ANY,
                                &status) != SZ_OK)
            return false;
        consumed += chunk;
        boot_progress_report(BOOT_LOAD_ENGINE, (uint32_t)state.dicPos, load_total);
        /* An early end marker, or input that ran out, leaves the output short. */
        if (status == LZMA_STATUS_FINISHED_WITH_MARK || (!chunk && state.dicPos == before))
            return false;
    }
    /* The output is complete: only the end marker may follow. */
    SizeT rest = in - consumed;
    if (LzmaDec_DecodeToDic(&state, expanded, stream + consumed, &rest, LZMA_FINISH_END, &status) !=
            SZ_OK ||
        status != LZMA_STATUS_FINISHED_WITH_MARK || consumed + rest != in)
        return false;
    unfilter(p, out);
    boot_progress_report(BOOT_VERIFY_ENGINE, 0, (uint32_t)expanded);
    return crc32(out, expanded, BOOT_VERIFY_ENGINE) == le32(p + 24);
}

/* The ramdisk lies wherever the DTB (or x64's and x86's start info) says
 * (QEMU's -initrd, an Android boot image's ramdisk). It is decoded on ARM
 * through boot_cache.c's cached mapping. */
bool boot_bundle_prepare(struct platform_devices *d) {
    /* After the installed system's read from the eMMC, if any. */
    boot_progress_report(BOOT_CHECK_ENGINE, 0, 0);
#ifdef SOS2_PHONE
    if (d->initrd.start != SOS2_RAMDISK_START ||
        d->initrd.start + d->initrd.size > SOS2_RAMDISK_END)
        return false;
#endif
    const unsigned char *source = (const void *)(uintptr_t)d->initrd.start;
    size_t size = (size_t)d->initrd.size;
    uintptr_t destination;
    if (!header(source, size) || !boot_memory_resources(d, le32(source + 16), &destination) ||
        !arm_boot_cache_begin(d, (uintptr_t)source, size, destination, le32(source + 16),
                              ARM_BOOT_DECODE))
        return false;
    bool decoded = boot_bundle_decode(source, size, (void *)destination, le32(source + 16));
    /* This includes failure paths: no dirty output or cached alias survives. */
    arm_boot_cache_end();
    if (decoded) d->initrd = (struct memory_region){destination, le32(source + 16)};
    return decoded;
}
