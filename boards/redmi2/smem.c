#include "wcn.h"
#include "qcom/io.h"

/* The memory shared with the other processors: its heap, the auxiliary
 * region some items lie in (the RPM's message RAM) and the hardware mutex
 * that guards both. */
#define HEAP    ((volatile unsigned char *)0x86300000)
#define AUX     ((volatile unsigned char *)0x60000)
#define MUTEX_3 0x01908000u

enum {
    SIZE = 0x100000,
    AUX_SIZE = 0x8000,
    FREE = 196, /* the global heap's cursor, then what is left of it */
    TOC = 208,
    ITEMS = 512,
    HEADER = TOC + 16 * ITEMS,
    PTABLE_BYTES = 4096,
    PTABLE_HEADER = 32,
    PTABLE_ENTRY = 48,
    PART_HEADER = 32,
    ITEM_HEADER = 16
};

struct partition {
    volatile unsigned char *base;
    unsigned uncached, cached;
};

static char error[64];

const char *smem_error(void) { return error; }

static int invalid(const char *why, uint32_t a, uint32_t b) {
    char *p = stpcpy(stpcpy(stpcpy(error, "SMEM "), why), " ");
    hex_digits(stpcpy(hex_digits(p, a, 8), "/"), b, 8);
    return SMEM_INVALID;
}

static bool lock(void) {
    write32(MUTEX_3, 1);
    return read32(MUTEX_3) == 1;
}

static void unlock(void) { write32(MUTEX_3, 0); }

static int check_header(void) {
    uint32_t free = shared_get(HEAP + FREE), available = shared_get(HEAP + FREE + 4),
             version = shared_get(HEAP + 64 + 7 * 4), initialized = shared_get(HEAP + 192);
    if (initialized != 1 || shared_get(HEAP + 204) || (version >> 16) != 11)
        return invalid("header/version", initialized, version);
    if ((free & 7) || free < HEADER || free > SIZE || available > SIZE - free)
        return invalid("global bounds", free, available);
    return 0;
}

/* The vendor ignores a slot if any of these three fields is zero, before
 * reading its partition header. In particular, a zero-cacheline slot can
 * retain an old offset/size/host pair without creating a private namespace. */
static bool active_slot(const volatile unsigned char *e) {
    return shared_get(e) && shared_get(e + 4) && shared_get(e + 16);
}

/* SMEM v11 can contain private heaps as well as the legacy global TOC. The
 * bootloader's $TOC lives in the final 4 KiB; only read a partition's body if
 * its host pair grants APPS access. Metadata is checked under mutex 3 before
 * using offsets. Selection follows the vendor's first matching APPS/peer
 * slot; other processors' partition bodies are never inspected. */
static int select_heap(unsigned peer, struct partition *part, unsigned *global_limit) {
    enum { TABLE_AT = SIZE - PTABLE_BYTES };

    volatile unsigned char *table = HEAP + TABLE_AT, *selected = 0;
    *part = (struct partition){0};
    *global_limit = SIZE;
    if (shared_get(table) != 0x434f5424) return 0;
    unsigned count = shared_get(table + 8);
    if (shared_get(table + 4) != 1 || count > (PTABLE_BYTES - PTABLE_HEADER) / PTABLE_ENTRY)
        return invalid("table version/count", shared_get(table + 4), count);
    *global_limit = TABLE_AT;
    for (unsigned i = 0; i < count; ++i) {
        volatile unsigned char *e = table + PTABLE_HEADER + i * PTABLE_ENTRY;
        unsigned offset = shared_get(e), hosts = shared_get(e + 12);
        if (!active_slot(e)) continue;
        /* This conservative fence is only used for new global allocations.
         * Global reads and a peer's heap must not depend on another heap's
         * free pointer or on parsing unrelated partition descriptors. */
        if (offset < *global_limit) *global_limit = offset;
        if (!selected && (hosts == peer || hosts == (peer << 16))) selected = e;
    }
    if (!selected) return 0;
    unsigned offset = shared_get(selected), extent = shared_get(selected + 4);
    if ((offset & 7) || (extent & 7) || offset < HEADER || extent < PART_HEADER ||
        offset > TABLE_AT || extent > TABLE_AT - offset)
        return invalid("partition extent", offset, extent);
    /* Cacheline padding applies to cached items only. The vendor's flags=0
     * path uses eight-byte alignment regardless of the nonzero cacheline. */
    for (unsigned i = 0; i < count; ++i) {
        volatile unsigned char *e = table + PTABLE_HEADER + i * PTABLE_ENTRY;
        unsigned at = shared_get(e), size = shared_get(e + 4), hosts = shared_get(e + 12);
        if (hosts == peer || hosts == (peer << 16)) continue; /* Stock ignores later duplicates. */
        if (active_slot(e) && at <= TABLE_AT && size <= TABLE_AT - at && offset < at + size &&
            at < offset + extent)
            return invalid("partition overlap", offset, at);
    }
    volatile unsigned char *p = HEAP + offset;
    unsigned hosts = shared_get(p + 4), size = shared_get(p + 8), uncached = shared_get(p + 12),
             cached = shared_get(p + 16);
    if (shared_get(p) != 0x54525024 || (hosts != peer && hosts != (peer << 16)))
        return invalid("partition magic/hosts", shared_get(p), hosts);
    if (size < PART_HEADER || size > extent || (size & 7))
        return invalid("partition size", size, extent);
    if ((uncached & 7) || (cached & 7) || uncached < PART_HEADER || uncached > cached ||
        cached > size)
        return invalid("partition cursors", uncached, cached);
    *part = (struct partition){p, uncached, cached};
    return 1;
}

static int find_private(const struct partition *part, unsigned id, struct smem_item *out) {
    struct smem_item found = {0};
    uint32_t seen[ITEMS / 32] = {0};
    for (unsigned at = PART_HEADER; at < part->uncached;) {
        unsigned left = part->uncached - at;
        if (left < ITEM_HEADER) return invalid("private header", at, left);
        volatile unsigned char *p = part->base + at;
        unsigned tag = shared_get(p), size = shared_get(p + 4), padding = shared_get(p + 8),
                 data_pad = padding & 65535, header_pad = padding >> 16, item = tag >> 16;
        if ((tag & 65535) != 0xa5a5 || item < 8 || item >= ITEMS)
            return invalid("private item tag", at, tag);
        if (!size || (size & 7) || data_pad >= size || (header_pad & 7) ||
            header_pad > left - ITEM_HEADER || size > left - ITEM_HEADER - header_pad)
            return invalid("private item bounds", item, size);
        if (seen[item / 32] & 1u << item % 32) return invalid("duplicate private item", item, at);
        seen[item / 32] |= 1u << item % 32;
        if (item == id)
            found = (struct smem_item){p + ITEM_HEADER + header_pad, (size - data_pad + 7) & ~7u};
        at += ITEM_HEADER + header_pad + size;
    }
    if (!found.data) return SMEM_ABSENT;
    *out = found;
    return SMEM_FOUND;
}

static int find_global(unsigned id, struct smem_item *out) {
    volatile unsigned char *entry = HEAP + TOC + id * 16;
    /* The v11 allocated field is boolean; the vendor accepts any nonzero value. */
    if (!shared_get(entry)) return SMEM_ABSENT;
    uint32_t offset = shared_get(entry + 4), size = shared_get(entry + 8),
             aux = shared_get(entry + 12) & ~3u;
    bool global = !aux || aux == (uintptr_t)HEAP;
    uint32_t limit = global ? shared_get(HEAP + FREE) : AUX_SIZE;
    if (!global && aux != (uintptr_t)AUX) return invalid("global item region", id, aux);
    if ((offset & 7) || !size || (size & 7) || (global && offset < HEADER) || offset > limit ||
        size > limit - offset)
        return invalid("global item bounds", id, offset);
    for (unsigned i = 8; i < ITEMS; ++i)
        if (i != id) {
            volatile unsigned char *other = HEAP + TOC + i * 16;
            uint32_t other_aux = shared_get(other + 12) & ~3u;
            if (!shared_get(other) ||
                (global ? (other_aux && other_aux != (uintptr_t)HEAP) : other_aux != aux))
                continue;
            uint32_t at = shared_get(other + 4), length = shared_get(other + 8);
            if (at > UINT32_MAX - length || (offset < at + length && at < offset + size))
                return invalid("global item overlap", id, i);
        }
    *out = (struct smem_item){(global ? HEAP : AUX) + offset, size};
    return SMEM_FOUND;
}

/* The item in the peer's partition or, if it has none (part->base NULL) or
 * the item is nobody's, in the global heap. */
static int find(unsigned peer, unsigned id, struct smem_item *out, struct partition *part,
                unsigned *global_limit) {
    if (check_header()) return SMEM_INVALID;
    if (peer == SMEM_HOST_GLOBAL) return find_global(id, out);
    if (select_heap(peer, part, global_limit) < 0) return SMEM_INVALID;
    return part->base ? find_private(part, id, out) : find_global(id, out);
}

static int allocate(unsigned peer, unsigned id, unsigned size, struct smem_item *out) {
    struct partition part;
    unsigned limit;
    int result = find(peer, id, out, &part, &limit);
    if (result == SMEM_FOUND && out->size != size)
        return invalid("existing item size", out->size, size);
    if (result != SMEM_ABSENT) return result;
    if (part.base) {
        if (ITEM_HEADER + size > part.cached - part.uncached)
            return invalid("private heap full", id, part.cached - part.uncached);
        volatile unsigned char *p = part.base + part.uncached;
        for (unsigned i = 0; i < ITEM_HEADER + size; ++i) p[i] = 0;
        shared_put(p, 0xa5a5 | (id << 16));
        shared_put(p + 4, size);
        shared_put(p + 8, 0); /* no padding */
        /* Publish the complete item before moving the peer-visible frontier.
         * The cached frontier and all existing items remain untouched. */
        shared_put(part.base + 12, part.uncached + ITEM_HEADER + size);
        *out = (struct smem_item){p + ITEM_HEADER, size};
        return SMEM_FOUND;
    }
    uint32_t free = shared_get(HEAP + FREE), available = shared_get(HEAP + FREE + 4);
    if (free > limit) return invalid("global/partition overlap", free, limit);
    if (size > available || size > limit - free)
        return invalid("global heap full", size, limit - free);
    for (unsigned i = 8; i < ITEMS; ++i) {
        volatile unsigned char *p = HEAP + TOC + i * 16;
        if (!shared_get(p) || ((shared_get(p + 12) & ~3u) &&
                               (shared_get(p + 12) & ~3u) != (uintptr_t)HEAP))
            continue;
        uint32_t at = shared_get(p + 4), n = shared_get(p + 8);
        if (at > free || n > free - at) return invalid("global allocated extent", i, at);
    }
    for (unsigned i = 0; i < size; ++i) HEAP[free + i] = 0;
    volatile unsigned char *entry = HEAP + TOC + id * 16;
    shared_put(entry + 4, free);
    shared_put(entry + 8, size);
    shared_put(entry + 12, 0);
    shared_put(HEAP + FREE, free + size);
    shared_put(HEAP + FREE + 4, available - size);
    shared_put(entry, 1);
    *out = (struct smem_item){HEAP + free, size};
    return SMEM_FOUND;
}

enum smem_status smem_find(unsigned peer, unsigned id, struct smem_item *out) {
    error[0] = 0;
    if (!lock()) return SMEM_BUSY;
    struct partition part;
    unsigned limit;
    int result = find(peer, id, out, &part, &limit);
    unlock();
    return result;
}

enum smem_status smem_allocate(unsigned peer, unsigned id, unsigned size, struct smem_item *out) {
    error[0] = 0;
    if (!lock()) return SMEM_BUSY;
    int result = allocate(peer, id, size, out);
    unlock();
    return result;
}

enum smem_status smem_find_channel(unsigned peer, const char *name, struct smem_item *info,
                                   struct smem_item *fifo) {
    /* The channel tables and their first info and FIFO items; the peer's edge
     * with this processor in the entries' flags. */
    static const unsigned tables[][3] = {{13, 14, 338}, {266, 138, 202}};
    unsigned edge = peer == SMEM_HOST_RPM ? 15 : 6, record = peer == SMEM_HOST_RPM ? 88 : 40;
    bool found = false;
    for (unsigned table = 0; table < 2; ++table) {
        struct smem_item entries;
        enum smem_status result = smem_find(peer, tables[table][0], &entries);
        if (result == SMEM_INVALID) return result;
        if (result != SMEM_FOUND) continue;
        if (!entries.size || entries.size % 32 || entries.size > 64 * 32)
            return invalid("SMD table size", tables[table][0], entries.size);
        for (unsigned i = 0; i < entries.size / 32; ++i) {
            volatile unsigned char *p = entries.data + i * 32;
            if (!shared_get(p + 28)) continue;
            uint32_t flags = shared_get(p + 24), cid = shared_get(p + 20);
            if ((flags & 255) != edge || !p[0]) continue;
            char candidate[20];
            for (unsigned j = 0; j < 20; ++j) candidate[j] = (char)p[j];
            candidate[19] = 0; /* Stock truncates the fixed-width name after copying. */
            if (strcmp(candidate, name)) continue;
            if (found) return invalid("SMD duplicate channel", edge, cid);
            if (cid >= 64 || ((flags >> 8) & 15) != 2)
                return invalid("SMD channel flags/id", flags, cid);
            result = smem_find(peer, tables[table][1] + cid, info);
            if (result == SMEM_FOUND) result = smem_find(peer, tables[table][2] + cid, fifo);
            if (result != SMEM_FOUND) return result;
            if (info->size != record || !smd_fifo_size_valid(fifo->size))
                return invalid("SMD info/FIFO size", info->size, fifo->size);
            found = true;
        }
    }
    return found ? SMEM_FOUND : SMEM_ABSENT;
}
