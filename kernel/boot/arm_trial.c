#include "arm_trial.h"

#ifdef ARM_TRIALS
#include "arm/arm.h"
#include "arguments.h"
#include "board.h"
#include "bundle.h"
#include "layout.h"
#include "memory.h"
#include "process/kernel_io.h"
#include "storage/storage.h"
#include "platform.h"
#include "system/sha256.h"
#include "system/update.h"
#include "wire.h"

enum { PREFIX = 4096 }; /* of an image: its header and the kernel's */

extern _Noreturn void arm_trial_jump(const void *image, uint32_t bytes, uintptr_t dtb,
                                     const struct arm_trial *handoff);
static struct arm_trial current;

/* Called by the alternate boot entry after clearing the new kernel's BSS.
 * The handoff lives above both kernels and is free to reuse after this. */
void arm_trial_enter(const struct arm_trial *handoff) { current = *handoff; }

const struct arm_trial *arm_trial_current(void) { return current.minutes ? &current : 0; }

/* The parts of an Android boot image, by its header: the kernel after it, the
 * ramdisk and, in version 2 (the tablet's), a device tree, each from a page
 * on; their sizes and places. */
struct boot_image {
    uint32_t kernel, ramdisk, tree;
    uint64_t ramdisk_at, tree_at, end;
};

static uint64_t next_page(uint64_t at) {
    return (at + ANDROID_PAGE - 1) & ~(uint64_t)(ANDROID_PAGE - 1);
}

static struct boot_image boot_image_parts(const unsigned char *h) {
    struct boot_image image = {.kernel = le32(h + 8), .ramdisk = le32(h + 16),
                               .tree = le32(h + 40) == 2 ? le32(h + 1648) : 0};
    image.ramdisk_at = next_page(ANDROID_PAGE + (uint64_t)image.kernel);
    image.tree_at = next_page(image.ramdisk_at + image.ramdisk);
    image.end = next_page(image.tree_at + image.tree);
    return image;
}

struct layout {
    uint32_t end, kernel, ramdisk, tree, tree_size;
};

/* Read only the first PREFIX bytes. The normal update checks also apply. */
static bool layout(const unsigned char *h, uint32_t size, struct layout *l) {
    const struct boot_image image = boot_image_parts(h);
    if (memcmp(h, "ANDROID!", 8) || le32(h + 36) != ANDROID_PAGE ||
        le32(h + 12) != SOS2_KERNEL_START || image.kernel < 128 || !image.ramdisk ||
        image.end > size)
        return false;
    l->ramdisk = (uint32_t)image.ramdisk_at;
    const unsigned char *raw = h + ANDROID_PAGE;
#ifdef SOS2_PHONE
    l->kernel = le32(raw + 44); /* zImage file end, before the appended DTB */
    if (le32(raw + 36) != 0x016f2818 || l->kernel < 128 || l->kernel >= image.kernel ||
        (l->kernel & 3) || le32(h + 20) != SOS2_RAMDISK_START ||
        image.ramdisk > SOS2_RAMDISK_END - SOS2_RAMDISK_START)
        return false;
    l->tree = ANDROID_PAGE + l->kernel;
    l->tree_size = image.kernel - l->kernel;
#else
    /* tools/package/gta7lite.py emits gzip without optional fields and
     * with the Image header in the first stored DEFLATE block. */
    if (memcmp(raw, "\x1f\x8b\x08\0", 4) || raw[10] > 1 || le16(raw + 11) < 128)
        return false;
    raw += 15;
    if (le64(raw + 8) != 0x80000 || memcmp(raw + 56, "ARM\x64", 4)) return false;
    l->kernel = image.kernel;
    l->tree = (uint32_t)image.tree_at;
    l->tree_size = image.tree;
#endif
    l->end = le32(raw + 68);
    return le32(raw + 64) == ARM_TRIAL_MAGIC && l->end <= SOS2_KERNEL_LIMIT &&
           l->end > SOS2_KERNEL_START + l->kernel && l->tree_size;
}

#ifdef SOS2_BOARD_GTA7LITE
/* How the page at offset begins. */
static bool image_is(uint64_t offset, const void *bytes, size_t n) {
    const unsigned char *piece = update_image_piece((uint32_t)offset, 1);
    return piece && !memcmp(piece, bytes, n);
}
#endif

/* An Android image the device's loader (lk2nd, the Nexus 5's bootloader or
 * the tablet's LK) starts as the installed system: the kernel at its address,
 * the compressed resources as the ramdisk, no second stage, and a command
 * line that keeps data on the installed system's storage, parsed as the next
 * boot will: its sos2.* arguments all fit what the kernel keeps. */
bool update_image_valid(uint32_t size) {
    const unsigned char *h = update_image_piece(0, 8);
    if (!h) return false;
    const struct boot_image image = boot_image_parts(h);
    const char *cmdline = (const char *)h + 64;
    char own[sizeof(((struct platform_devices *)0)->bootargs)];
    if (memcmp(h, "ANDROID!", 8) || image.kernel < 64 || le32(h + 12) != SOS2_KERNEL_START ||
        le32(h + 24) || le32(h + 36) != ANDROID_PAGE || !memchr(cmdline, 0, 512) ||
        !all_zero(h + 608, 1024) || !boot_storage_installed(cmdline) ||
        !boot_arguments_own(own, sizeof(own), cmdline))
        return false;
#ifdef SOS2_BOARD_GTA7LITE
    /* tools/package/gta7lite.py's: header version 2, a gzip kernel, no
     * recovery DTBO, a device tree or DT table, Samsung's trailer, and LK's
     * 64-bit switch on the command line. The trailer ends the image 16 bytes
     * into a page; zeros fill the staged one's last page or sector. */
    const char *rest;
    size_t n;
    uint64_t last = size - image.end;
    if (le32(h + 40) != 2 || le32(h + 1632) || le32(h + 1644) != 1660 || !image.tree ||
        !boot_argument_count(cmdline, "bootopt=64S3,32N2,64N2", &rest, &n) || n ||
        image.end >= size || last > ANDROID_PAGE || !image_is(ANDROID_PAGE, "\x1f\x8b", 2) ||
        !(image_is(image.tree_at, "\xd0\x0d\xfe\xed", 4) ||
          image_is(image.tree_at, "\xd7\xb7\xab\x1e", 4)))
        return false;
    const unsigned char *trailer = update_image_piece((uint32_t)image.end, (unsigned)last / 512);
    if (!trailer || memcmp(trailer, "SEANDROIDENFORCE", 16) || !all_zero(trailer + 16, last - 16))
        return false;
#else
    /* The DTB after the kernel, whose zImage header gives its place, and the
     * ramdisk where the loader puts one. */
    if (le32(h + 20) != SOS2_RAMDISK_START || le32(h + 32) != SOS2_KERNEL_LIMIT ||
        le32(h + ANDROID_PAGE + 0x24) != 0x016f2818 || image.end != size)
        return false;
#endif
    const unsigned char *resources = update_image_piece((uint32_t)image.ramdisk_at, 1);
    return resources && boot_bundle_header(resources, image.ramdisk);
}

static bool read_part(enum system_region region, uint32_t at, uint8_t *out, uint32_t n) {
    unsigned skip = at % 512;
    if (!storage_read(region, at / 512, out, (skip + n + 511) / 512)) return false;
    if (skip) memmove(out, out + skip, n);
    return true;
}

/* The Android bootloader has already patched the installed device tree
 * with this boot's memory, display and other hardware state. Reuse it only
 * if the two images ship the same tree (or DT table on the tablet). */
bool arm_trial_compatible(uint32_t size) {
    struct layout installed, staged;
    uint8_t a[PREFIX] __attribute__((aligned(4))), b[PREFIX] __attribute__((aligned(4)));
    if (!storage_read(SYSTEM_BOOT, 0, a, PREFIX / 512) ||
        !storage_read(SYSTEM_CACHE, 0, b, PREFIX / 512) ||
        !layout(a, SYSTEM_BOOT_LIMIT, &installed) || !layout(b, size, &staged) ||
        installed.tree_size != staged.tree_size)
        return false;
    for (uint32_t at = 0; at < staged.tree_size;) {
        uint32_t n = staged.tree_size - at;
        if (n > PREFIX - 512) n = PREFIX - 512;
        if (!read_part(SYSTEM_BOOT, installed.tree + at, a, n) ||
            !read_part(SYSTEM_CACHE, staged.tree + at, b, n) || memcmp(a, b, n))
            return false;
        at += n;
        watchdog_feed();
        kernel_io_wait();
    }
    return true;
}

#ifdef SOS2_BOARD_GTA7LITE
/* Unwrap only the packager's stored blocks, in place. A length and its
 * complement precede every block. Check both the gzip CRC and ISIZE. */
static uint32_t unpack(uint8_t *p, uint32_t size) {
    uint32_t at = 10, out = 0, end = size - 8;
    bool last = false;
    while (!last) {
        if (end - at < 5 || p[at] > 1) return 0;
        last = p[at] == 1;
        uint32_t n = le16(p + at + 1);
        if (n + le16(p + at + 3) != 65535 || n > end - at - 5) return 0;
        memmove(p + out, p + at + 5, n);
        at += n + 5;
        out += n;
    }
    return at == end && le32(p + end + 4) == out && le32(p + end) == crc32_ieee(p, out) ? out : 0;
}
#endif

/* Hash exactly the bytes we will execute, in a temporary arena. Keep the
 * original ramdisk intact until every check and all I/O have succeeded. */
static bool load(uint8_t *image, const struct arm_trial *next, struct layout *l) {
    struct sha256 hash;
    uint8_t digest[32];
    sha256_begin(&hash);
    uint32_t size = next->header.boot_size;
    for (uint32_t at = 0; at < size;) {
        uint32_t n = size - at;
        if (n > 64 * 1024) n = 64 * 1024;
        if (!storage_read(SYSTEM_CACHE, at / 512, image + at, n / 512)) return false;
        sha256_add(&hash, image + at, n);
        at += n;
        watchdog_feed();
    }
    sha256_end(&hash, digest);
    if (memcmp(digest, next->header.boot_sha256, sizeof(digest)) || !layout(image, size, l) ||
        le32(image + 16) != next->ramdisk_size)
        return false;
#ifdef SOS2_BOARD_GTA7LITE
    l->kernel = unpack(image + ANDROID_PAGE, l->kernel);
    if (l->kernel < 128 || (l->kernel & 3) ||
        le64(image + ANDROID_PAGE + 16) != l->end - SOS2_KERNEL_START)
        return false;
#endif
    return true;
}

void arm_trial_load(const struct platform_devices *d, struct arm_trial *next) {
    if (!d->initrd.size) return;
#ifdef SOS2_PHONE
    if (d->initrd.start != SOS2_RAMDISK_START) return;
#endif
    uintptr_t base;
    /* Reserve the whole possible new allocation, including its stacks and
     * zero-fill. The handoff must survive clearing BSS in the new kernel. */
    size_t space = next->header.boot_size + sizeof(*next);
    struct platform_devices ranges = *d;
    ranges.kernel.size = SOS2_KERNEL_LIMIT - ranges.kernel.start;
    if (ranges.initrd.size < next->ramdisk_size) ranges.initrd.size = next->ramdisk_size;
    if (!boot_memory_available(&ranges, d->initrd.start, next->ramdisk_size) ||
        !boot_memory_resources(&ranges, space, &base) ||
        !arm_boot_cache_begin(d, d->initrd.start, next->ramdisk_size, base, space, ARM_BOOT_TRIAL))
        return;
    uint8_t *image = (void *)base;
    struct arm_trial *handoff = (void *)(base + next->header.boot_size);
    struct layout l;
    bool ok = load(image, next, &l);
    if (ok) {
        ranges.kernel.size = l.end - ranges.kernel.start;
        ok = !boot_handoff_screen(&ranges, false);
        *handoff = *next;
    }
    if (!ok) {
        arm_boot_cache_end();
        return;
    }
    /* The old kernel no longer needs its ramdisk. Use the firmware's
     * original address so normal boot memory and SORZ checks still apply. */
    for (uint32_t at = 0; at < next->ramdisk_size;) {
        uint32_t n = next->ramdisk_size - at;
        if (n > 64 * 1024) n = 64 * 1024;
        memcpy((void *)(uintptr_t)(d->initrd.start + at), image + l.ramdisk + at, n);
        at += n;
        watchdog_feed();
    }
    arm_boot_cache_end();
    arm_trial_jump(image + ANDROID_PAGE, l.kernel, (uintptr_t)d->dtb.start, handoff);
}
#endif
