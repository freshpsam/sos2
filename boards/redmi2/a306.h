#ifndef SOS2_A306_H
#define SOS2_A306_H
#include <stdbool.h>
#include <stdint.h>

/* The Redmi 2's Adreno 306 (adreno.c), which the GPU service runs pages'
 * jobs on (gpu.c, include/adreno.h): its power, clocks, SMMU context banks,
 * command processor and tile memory (GMEM). The arena, kernel-owned pages
 * only its own table maps, holds what the boot's start runs on: that table
 * and a ring the command processor reads at ADRENO_RING_IOVA as in the
 * service's tables, with a read-only page of zeros after it. */
#define ADRENO_ARENA_SIZE 0xc000u
/* The root, the first gigabyte's middle table and the ring's leaves. */
#define ADRENO_RING_TABLE 0x2000u
#define ADRENO_RING       0x3000u
#define ADRENO_RING_WORDS 8192u
/* Zeros: the guard after the ring. */
#define ADRENO_SPARE 0xb000u
/* The A306's tile memory (GMEM), as Linux's adreno_device.c has it. */
#define ADRENO_GMEM_BYTES 0x20000u

struct adreno_io {
    void *context;
    uint32_t (*read)(void *, uintptr_t);
    void (*write)(void *, uintptr_t, uint32_t);
    uint64_t (*now)(void *);
    void (*barrier)(void *);
    bool (*restore)(void *, unsigned context_bank);
};

struct adreno_progress;

struct adreno_device {
    struct adreno_io io;
    unsigned char *memory; /* the arena the boot's start runs on */
    /* The ring the engine runs: the arena's at boot, then the service's. */
    uint32_t *ring;
    const unsigned char *pm4, *pfp;
    unsigned pm4_size, pfp_size;
    unsigned ring_write;
    /* powered: the OXILI power domain is on (some clocks may be off);
     * clocked: all five clocks too, so GPU registers may be touched;
     * quarantined: the GPU was powered when it failed, so it stays off and
     * its arena is never reused; collapsed: off as KGSL's slumber, to start
     * again. */
    bool powered, clocked, running, quarantined, attempted, collapsed;
};

bool adreno_firmware_valid(const void *pm4, unsigned pm4_size, const void *pfp, unsigned pfp_size);
/* The GPU on, its engine running on the arena's table and ring. */
bool adreno_init(struct adreno_device *, const struct adreno_io *, void *arena, const void *pm4,
                 unsigned pm4_size, const void *pfp, unsigned pfp_size);
/* An idle GPU's power domain off, as Linux's slumber; false if it is not idle
 * (it runs on) or its domain stays on. */
bool adreno_slumber(struct adreno_device *);
/* Off whatever it was doing, as KGSL's recovery takes it down: the engine
 * halted and held in reset, then off as at slumber. */
void adreno_power_down(struct adreno_device *);
/* On again after either: power, clocks, both context banks on the table at
 * ttbr0, then the engine on ring, which that table maps at ADRENO_RING_IOVA:
 * its start-up packets from word 0, ring_write the next free word, the mark
 * register zero, the service's errors and stalls latched. False: it is off
 * again, quarantined if it would not go off. */
bool adreno_wake(struct adreno_device *, uint32_t *ring, uint32_t ttbr0);
/* The GPU stopped for the boot: no DMA, its domain collapsed. */
void adreno_disable(struct adreno_device *);
/* With the GPU idle: both context banks on the table at ttbr0, or their TLBs
 * emptied; false if that did not take. */
bool adreno_use_table(struct adreno_device *, uint32_t ttbr0);
bool adreno_tlb_empty(struct adreno_device *);
/* What the service's jobs did since the last look (include/adreno.h). */
void adreno_read_progress(struct adreno_device *, struct adreno_progress *);
/* The ring's words up to wptr are ready. */
void adreno_ring_kick(struct adreno_device *, uint32_t wptr);
/* GMEM wiped from the zeros every service table maps, by packets on the
 * ring from *wptr, which is left after them. */
void adreno_gmem_wipe_ring(struct adreno_device *, uint32_t *wptr);
#endif
