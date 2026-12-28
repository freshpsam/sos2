#include "memory.h"
#include "layout.h"
#include "memory/page_alloc.h"
#include "user_abi.h"

/* What the page pool lies below: on x64 and x86 the user window, since a
 * PC's RAM mostly lies above 4 GiB and x86's window lies above its RAM's
 * identity map; elsewhere 4 GiB. */
#if defined(__x86_64__) || defined(__i386__)
#define POOL_LIMIT USER_BASE
#else
#define POOL_LIMIT (1ull << 32)
#endif

/* Whether r lies inside one reported RAM region. Firmware may list the regions
 * in any order, so every one is checked. */
static bool in_ram(const struct platform_devices *d, struct memory_region r) {
    if (!r.size || r.start > UINT64_MAX - r.size) return false;
    for (size_t i = 0; i < d->ram_region_count; ++i) {
        const struct memory_region *ram = &d->ram_regions[i];
        if (ram->start <= r.start && ram->size <= UINT64_MAX - ram->start &&
            r.start + r.size <= ram->start + ram->size)
            return true;
    }
    return false;
}

static struct memory_region screen_region(const struct platform_devices *d) {
    return (struct memory_region){(uintptr_t)d->framebuffer.pixels, d->framebuffer_size};
}

const char *boot_handoff_memory(const struct platform_devices *d) {
    if (!in_ram(d, d->kernel)) return "kernel outside reported RAM";
    if (d->dtb.size && !in_ram(d, d->dtb)) return "device tree outside reported RAM";
    if (regions_overlap(d->kernel, d->dtb)) return "device tree overlaps kernel";
    for (size_t i = 0; i < d->reserved_region_count; ++i) {
        const struct memory_region *r = &d->reserved_regions[i];
        if (r->size > UINT64_MAX - r->start) return "invalid reserved memory";
        if (regions_overlap(d->kernel, *r)) return "kernel overlaps reserved memory";
    }
    /* A bad ramdisk is turned away before the first paint into the
     * framebuffer; the resources themselves are checked as they expand
     * (kernel/boot/bundle.c). */
    if (d->initrd.start || d->initrd.size) {
        if (!in_ram(d, d->initrd)) return "invalid ramdisk handoff";
        if (regions_overlap(d->initrd, screen_region(d)) || regions_overlap(d->initrd, d->kernel) ||
            regions_overlap(d->initrd, d->dtb))
            return "ramdisk overlaps boot data or the framebuffer";
    }
    return 0;
}

static const char *screen_error(const struct platform_devices *d, bool reserved) {
    static const struct memory_region user = {USER_BASE, USER_END - USER_BASE};
    const struct memory_region fb = screen_region(d);
    if (!in_ram(d, fb) || fb.start + fb.size >= 1ull << 32 || regions_overlap(fb, user))
        return "framebuffer outside reported RAM";
    for (size_t i = 0; i < d->reserved_region_count && reserved; ++i) {
        const struct memory_region *r = &d->reserved_regions[i];
        if (r->size > UINT64_MAX - r->start) return "invalid reserved memory";
        reserved = r->start > fb.start || fb.start + fb.size > r->start + r->size;
    }
    if (reserved) return "framebuffer has no memory reservation";
    return regions_overlap(fb, d->kernel) || regions_overlap(fb, d->dtb)
               ? "framebuffer overlaps boot data"
               : 0;
}

const char *boot_handoff_screen(struct platform_devices *d, bool reserved) {
    const char *error = screen_error(d, reserved);
    if (error) d->framebuffer_size = 0;
    return error ? error : boot_handoff_memory(d);
}

static struct memory_region obstacle(const struct platform_devices *d, unsigned i) {
    if (i < d->reserved_region_count) return d->reserved_regions[i];
    switch (i - d->reserved_region_count) {
        case 0: return d->kernel;
        case 1: return d->dtb;
        case 2: return screen_region(d);
        default: return d->initrd;
    }
}

bool boot_memory_available(const struct platform_devices *d, uint64_t start, uint64_t size) {
    if (!size || start & 4095 || start >= SOS2_RAM_END || size > SOS2_RAM_END - start) return false;
    const struct memory_region pages = {start, (size + 4095) & ~4095ull};
    if (!in_ram(d, pages)) return false;
    for (unsigned i = 0; i < d->reserved_region_count + 3; ++i) {
        const struct memory_region r = obstacle(d, i);
        if (r.size > UINT64_MAX - r.start || (r.size && regions_overlap(r, pages))) return false;
    }
    return true;
}

/* Calls visit for each free stretch of RAM from SOS2_ARENA_START to limit,
 * clear of the firmware's reservations, the kernel, the DTB, the framebuffer
 * and the initrd; false on an impossible region. */
static bool free_stretches(const struct platform_devices *d, uint64_t limit,
                           void (*visit)(void *, uint64_t start, uint64_t length), void *context) {
    for (unsigned n = 0; n < d->ram_region_count; ++n) {
        struct memory_region ram = d->ram_regions[n];
        if (ram.size > UINT64_MAX - ram.start) return false;
        uint64_t end = ram.start + ram.size;
        if (end > limit) end = limit;
        uint64_t at = ram.start > SOS2_ARENA_START ? ram.start : SOS2_ARENA_START;
        if (at >= end || at > UINT64_MAX - 4095) continue;
        at = (at + 4095) & ~4095ull;
        while (at < end) {
            uint64_t gap_end = end, next = 0;
            for (unsigned i = 0; i < d->reserved_region_count + 4; ++i) {
                struct memory_region r = obstacle(d, i);
                if (r.size > UINT64_MAX - r.start) return false;
                if (!r.size || r.start + r.size <= at || r.start >= end) continue;
                if (r.start <= at) {
                    next = r.start + r.size >= end ? end : (r.start + r.size + 4095) & ~4095ull;
                    break;
                }
                if (r.start < gap_end) gap_end = r.start;
            }
            if (next) {
                at = next;
                continue;
            }
            uint64_t length = (gap_end & ~4095ull) - at;
            if (length) visit(context, at, length);
            if (gap_end == end) break;
            at = gap_end & ~4095ull;
            /* Include the page containing an unaligned reserved boundary. */
            if (at < gap_end) at += 4096;
        }
    }
    return true;
}

struct fit_search {
    uint64_t fit, best, best_size;
};

static void fit_visit(void *context, uint64_t start, uint64_t length) {
    struct fit_search *s = context;
    if (length >= s->fit && (!s->best_size || length < s->best_size)) {
        s->best = start;
        s->best_size = length;
    }
}

bool boot_memory_resources(const struct platform_devices *d, size_t size, uintptr_t *out) {
    uint64_t pages = ((uint64_t)size + 4095) & ~4095ull;
    /* On 2 MiB, for the shared code's blocks (kernel/process/elf_load.c). */
    struct fit_search search = {pages + 0x200000 - 4096, 0, 0};
    if (!size || !free_stretches(d, SOS2_RAM_END, fit_visit, &search) || !search.best_size)
        return false;
    *out = (uintptr_t)((search.best + 0x1fffff) & ~0x1fffffull);
    return true;
}

#ifdef __arm__
static void arena_visit(void *context, uint64_t start, uint64_t length) {
    struct memory_region *largest = context;
    if (length > largest->size) *largest = (struct memory_region){start, length};
}

bool boot_memory_arena(const struct platform_devices *d, uintptr_t *start, size_t *size) {
    const uint64_t maximum = (uint64_t)PAGE_POOL_PAGES * PAGE_SIZE;
    struct memory_region largest = {0, 0};
    if (!free_stretches(d, SOS2_RAM_END, arena_visit, &largest) || largest.size < (256u << 20))
        return false;
    *start = (uintptr_t)largest.start;
    *size = (size_t)(largest.size < maximum ? largest.size : maximum);
    return true;
}
#else
struct pool_search {
    struct memory_region *regions;
    unsigned count;
};

/* Keeps the BOOT_POOL_REGIONS largest stretches of at least 1 MiB. */
static void pool_visit(void *context, uint64_t start, uint64_t length) {
    struct pool_search *s = context;
    if (length < (1u << 20)) return;
    unsigned at = s->count;
    if (at == BOOT_POOL_REGIONS) {
        at = 0;
        for (unsigned i = 1; i < s->count; ++i)
            if (s->regions[i].size < s->regions[at].size) at = i;
        if (s->regions[at].size >= length) return;
    } else {
        ++s->count;
    }
    s->regions[at] = (struct memory_region){start, length};
}

unsigned boot_memory_pool(const struct platform_devices *d, uint64_t span,
                          struct memory_region regions[BOOT_POOL_REGIONS]) {
    struct pool_search search = {regions, 0};
    if (!free_stretches(d, POOL_LIMIT, pool_visit, &search) || !search.count) return 0;
    /* In address order, then within `span` bytes from the first's start to
     * the last's end, dropping the smaller stretch at either end first. */
    for (unsigned i = 1; i < search.count; ++i)
        for (unsigned j = i; j && regions[j - 1].start > regions[j].start; --j) {
            struct memory_region swap = regions[j];
            regions[j] = regions[j - 1];
            regions[j - 1] = swap;
        }
    unsigned first = 0, count = search.count;
    while (regions[first + count - 1].start + regions[first + count - 1].size -
               regions[first].start >
           span) {
        if (count == 1) {
            regions[first].size = span;
            break;
        }
        if (regions[first].size < regions[first + count - 1].size) ++first;
        --count;
    }
    for (unsigned i = 0; i < count; ++i) {
        regions[i] = regions[first + i];
        if (i && regions[i].start < regions[i - 1].start + regions[i - 1].size) return 0;
    }
    return count;
}
#endif
