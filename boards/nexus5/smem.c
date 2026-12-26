#include "nexus5.h"
#include "platform.h"

/* The memory MSM8974's processors share, at 0x0FA00000, as the stock kernel
 * uses it (arch/arm/mach-msm/smem.c, smd.c): a table of contents with an
 * entry per item, which lies there or in the RPM's message RAM, named as the
 * entry's base. Item 13 lists the SMD channels: channel n has its two
 * half-channel records in item 14 + n and its FIFOs in item 338 + n. */
enum {
    SMEM = 0x0fa00000,
    SMEM_SIZE = 0x200000,
    /* After four proc_comm records and 32 version words: the heap's info
     * (initialized, free offset, remaining), then an entry per item
     * (allocated, offset, size, auxiliary base). */
    HEAP_INFO = SMEM + 192,
    SMEM_TOC = SMEM + 208,
    TOC_ENTRY = 16,
    ITEM_CHANNELS = 13, /* entries of name[20], cid, type, ref_count */
    ITEM_SHARED = 14,   /* + cid */
    ITEM_FIFO = 338,    /* + cid */
    CHANNEL_ENTRY = 32,
    RPM_RAM = 0xfc428000,
    RPM_RAM_SIZE = 0x4000,
    MUTEX_SMEM = 0xfd484000 + 3 * 0x80, /* TCSR's hardware mutex 3 */
    APPS_PID = 1,
    WAIT_US = 20000,
    IPC = 0xf9011008 /* APCS: a bit interrupts another processor */
};

/* An item's address, inside shared memory or the RPM's message RAM. */
static uintptr_t item(unsigned id, uint32_t *size) {
    uintptr_t entry = SMEM_TOC + TOC_ENTRY * id;
    if (!mmio_read32(entry)) return 0;
    barrier();
    uint32_t offset = mmio_read32(entry + 4), bytes = mmio_read32(entry + 8);
    uint32_t aux = mmio_read32(entry + 12) & ~3u;
    uintptr_t base = aux ? aux : SMEM;
    uint32_t limit = !aux ? SMEM_SIZE : aux == RPM_RAM ? RPM_RAM_SIZE : 0;
    if (!limit || offset > limit || bytes > limit - offset || offset & 3) return 0;
    *size = bytes;
    return base + offset;
}

/* An item allocated in the global heap, as smem.c's smem_alloc2 allocates
 * it: under the mutex, which the apps processor owns while it reads 1 (its
 * PID) back, the item's table entry then the heap's free offset and what
 * remains. An item already there is taken if its size matches. */
uintptr_t nexus5_smem_alloc(unsigned id, uint32_t size) {
    size = (size + 7) & ~7u;
    uint64_t start = time_us();
    for (;;) {
        write32(MUTEX_SMEM, APPS_PID);
        if (mmio_read32(MUTEX_SMEM) == APPS_PID) break;
        if (time_us() - start >= WAIT_US) return 0;
    }
    uintptr_t entry = SMEM_TOC + TOC_ENTRY * id, address = 0;
    uint32_t free = mmio_read32(HEAP_INFO + 4), remaining = mmio_read32(HEAP_INFO + 8);
    if (mmio_read32(entry)) {
        uint32_t found = 0;
        address = item(id, &found);
        if (found != size) address = 0;
    } else if (mmio_read32(HEAP_INFO) == 1 && !(free & 7) && free >= 8400 && free <= SMEM_SIZE &&
               remaining >= size && remaining <= SMEM_SIZE - free) {
        address = SMEM + free;
        for (uint32_t off = 0; off < size; off += 4) write32(address + off, 0);
        write32(HEAP_INFO + 4, free + size);
        write32(HEAP_INFO + 8, remaining - size);
        write32(entry + 4, free);
        write32(entry + 8, size);
        write32(entry + 12, 0);
        write32(entry, 1);
    }
    barrier();
    write32(MUTEX_SMEM, 0);
    return address;
}

bool nexus5_smem_channel(const char *name, unsigned edge, struct nexus5_smem_channel *out) {
    uint32_t size = 0;
    uintptr_t table = item(ITEM_CHANNELS, &size);
    if (!table) return false;
    for (uint32_t at = 0; at + CHANNEL_ENTRY <= size; at += CHANNEL_ENTRY) {
        uintptr_t entry = table + at;
        bool match = mmio_read32(entry + 28) != 0 && (mmio_read32(entry + 24) & 0xff) == edge;
        for (size_t i = 0; match && i <= strlen(name); ++i)
            match = *(volatile const char *)(entry + i) == name[i];
        if (!match) continue;
        uint32_t cid = mmio_read32(entry + 20);
        if (cid >= 64) return false;
        out->records = item(ITEM_SHARED + cid, &out->records_size);
        out->fifo = item(ITEM_FIFO + cid, &out->fifo_size);
        return out->records && out->fifo;
    }
    return false;
}

void nexus5_ring(unsigned bit) {
    barrier();
    write32(IPC, 1u << bit);
}
