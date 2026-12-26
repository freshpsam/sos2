/* Two small kernels for tests/arm_trials.py. Use the actual entry, caches,
 * memory checks, update service and relocation, with a simulated device. */
#include "boot/arm_trial.h"
#include "boot/layout.h"
#include "storage/storage.h"
#include "system/update.h"
#include "board.h"
#include "machine.h"
#include "platform.h"
#include "boot/runtime_files.h"
#include "boot/bundle.h"
#include "wire.h"

#ifdef SOS2_BOARD_NEXUS5
enum { DTB = 0x02700000, RAM = 0, END = 0x80000000, FB = 0x78000000 };
#elif defined(SOS2_BOARD_REDMI2)
enum { DTB = 0x81e00000, RAM = 0x80000000, END = 0xc0000000, FB = 0x8e000000 };
#else
enum { DTB = 0x50000000, RAM = 0x40000000, END = 0x60000000, FB = 0x57000000 };
#define SOS2_RAMDISK_START 0x51b00000
#endif
enum { RD = SOS2_RAMDISK_START };
enum { SLOT = 32 << 20, PID = 17 };
#define BOOT ((uint8_t *)(uintptr_t)TEST_DISK)
#define CACHE (BOOT + SLOT)
#define UPDATE (CACHE + SLOT)
#define RECORD (UPDATE - 512)
#define HEADER ((struct user_update_header *)UPDATE)
#define CHECK(x) do { if (!(x)) panic("failed: " #x "\n"); } while (0)
#define CALL(op, p, n) system_update_call(PID, 0, USER_UPDATE_##op, (uintptr_t)(p), n)

static void semihost(uintptr_t op, const void *ptr) {
#ifdef __aarch64__
    register uintptr_t a asm("x0") = op, b asm("x1") = (uintptr_t)ptr;
    asm volatile("hlt #0xf000" : "+r"(a) : "r"(b) : "memory");
#else
    register uintptr_t a asm("r0") = op, b asm("r1") = (uintptr_t)ptr;
    asm volatile("svc #0x123456" : "+r"(a) : "r"(b) : "memory");
#endif
}

static _Noreturn void quit(unsigned code) {
    uintptr_t status[] = {0x20026, code};
    semihost(0x20, status);
    for (;;) { }
}

_Noreturn void panic(const char *message) {
    semihost(4, message);
    quit(1);
}

const struct board_drivers board_drivers = {0};
unsigned cpu_records[64], arm_cpu_boot[64], arm_process_vectors[64];
void arm_cpu_secondary(void) { panic("unexpected secondary CPU"); }
static uint64_t now;
static unsigned writes, restarts;
static bool fail_sync;
uint64_t time_us(void) { return now; }
const char *machine_restart(void) { ++restarts; return "restart"; }
void kernel_io_wait(void) { }
bool fs_persistent_ready(void) { return true; }
const struct runtime_file *runtime_file_find(const char *path) { return 0; }
const void *runtime_file_data(const struct runtime_file *file) { return 0; }

bool vm_copy_from_user(const struct vm_space *s, void *out, user_ptr p, size_t n) {
    memcpy(out, (void *)(uintptr_t)p, n);
    return true;
}

bool vm_copy_to_user(const struct vm_space *s, user_ptr p, const void *in, size_t n) {
    memcpy((void *)(uintptr_t)p, in, n);
    return true;
}

bool storage_init(const struct platform_devices *d, bool installed) { return installed; }
uint64_t storage_sectors(enum system_region r) { return SLOT / 512; }
bool storage_sync(void) { return !fail_sync; }

static uint8_t *area(enum system_region r, uint64_t at, unsigned n) {
    CHECK((r == SYSTEM_BOOT || r == SYSTEM_CACHE) && at + n <= SLOT / 512);
    return (r == SYSTEM_BOOT ? BOOT : CACHE) + at * 512;
}

bool storage_read(enum system_region r, uint64_t at, void *out, unsigned n) {
    memcpy(out, area(r, at, n), n * 512);
    return true;
}

bool storage_write(enum system_region r, uint64_t at, const void *in, unsigned n) {
    if (r == SYSTEM_BOOT) {
        ++writes;
#ifdef FAILED_WRITE
        if (at) return false;
#endif
    }
    memcpy(area(r, at, n), in, n * 512);
    return true;
}

#ifndef CANDIDATE
static void stage(void) {
    CHECK(!CALL(BEGIN, UPDATE, USER_UPDATE_HEADER));
    for (uint32_t at = USER_UPDATE_HEADER; at < HEADER->total_size;) {
        uint32_t n = HEADER->total_size - at;
        if (n > 8197) n = 8197;
        CHECK(!CALL(WRITE, UPDATE + at, n));
        at += n;
    }
}
#endif

void kernel_main(const void *dtb) {
    struct platform_devices d = {
        .bootargs = "sos2.storage=installed", .dtb = {DTB, 4096}, .initrd = {RD, 4096},
        .kernel = {(uintptr_t)__image_start, (uintptr_t)(__image_end - __image_start)},
        .ram_region_count = 1, .ram_regions = {{RAM, END - RAM}},
        .framebuffer.pixels = (void *)(uintptr_t)FB, .framebuffer_size = 4096,
    };
    system_update_trial_boot(&d);
    system_update_init(&d);
#ifdef CANDIDATE
    struct user_update_info info;
    CHECK((uintptr_t)dtb == DTB && arm_trial_current() && arm_trial_current()->minutes == 2);
    CHECK(!memcmp(RECORD, (uint8_t[512]){0}, 512));
    CHECK(!strcmp(d.bootargs, "sos2.storage=installed sos2.test=1"));
    CHECK(d.initrd.size == 8193 && le32((void *)(uintptr_t)RD) == BOOT_BUNDLE_MAGIC);
    CHECK(!system_update_info(0, (uintptr_t)&info) && (info.flags & USER_UPDATE_TRIAL));
    CHECK(CALL(BEGIN, UPDATE, USER_UPDATE_HEADER) == USER_EBUSY);
#ifdef SOS2_BOARD_GTA7LITE
    CHECK(system_update_boot_begin(16384));
#endif
    uint8_t wrong[32];
    memcpy(wrong, HEADER->boot_sha256, sizeof(wrong));
    wrong[0] ^= 1;
    CHECK(CALL(KEEP, HEADER->boot_sha256, 31) == USER_EINVAL && !writes);
    CHECK(CALL(KEEP, 0, 32) == USER_EINVAL && !writes);
    CHECK(CALL(KEEP, HEADER->boot_sha256, 0) == USER_EINVAL && !writes);
    CHECK(CALL(KEEP, wrong, 32) == USER_EINVAL && !writes);
    CHECK(!system_update_info(0, (uintptr_t)&info) && info.state != USER_UPDATE_FAILED &&
          (info.flags & USER_UPDATE_TRIAL));
    CACHE[5000] ^= 1;
    CHECK(CALL(KEEP, 0, 0) == USER_EINVAL && !writes);
    CACHE[5000] ^= 1;
    now = 119999999;
    CHECK(!system_update_pending());
#ifdef ROLLBACK
    ++now;
    CHECK(system_update_pending() && CALL(KEEP, 0, 0) == USER_EINVAL &&
          CALL(KEEP, HEADER->boot_sha256, 32) == USER_EINVAL);
    system_update_service();
    CHECK(restarts == 1 && !writes);
#else
    CHECK(CALL(KEEP, HEADER->boot_sha256, 32) == USER_EAGAIN);
    ++now;
    CHECK(!system_update_pending() && CALL(RESTART, 0, 0) == USER_EBUSY);
    CHECK(system_update_call(99, 0, USER_UPDATE_KEEP, 0, 0) == USER_EBUSY);
    system_update_release(PID); /* The write must continue after Shell closes. */
    CHECK(writes && !system_update_pending() && !system_update_on_trial());
    CHECK(!system_update_info(0, (uintptr_t)&info));
#ifdef FAILED_WRITE
    CHECK(info.state == USER_UPDATE_FAILED && !le32(BOOT) && !restarts);
#else
    CHECK(info.state == USER_UPDATE_DONE && CALL(KEEP, 0, 0) == USER_EINVAL);
    CHECK(!memcmp(BOOT, UPDATE + USER_UPDATE_HEADER, HEADER->boot_size));
#endif
#endif
    quit(0);
#else
    CHECK(CALL(KEEP, 0, 0) == USER_EINVAL);
    stage();
    CHECK(CALL(TRY, 0, 0) == USER_EINVAL && CALL(TRY, 0, 1441) == USER_EINVAL);
    CACHE[5100] ^= 1;
    CHECK(CALL(TRY, 0, 2) == USER_EIO && !writes);
    /* A sound candidate cannot reuse a different firmware-patched tree.
     * Change the installed tree, leaving the update and its digest intact. */
#ifdef SOS2_BOARD_GTA7LITE
    uint32_t tree = 2048 + ((le32(BOOT + 8) + 2047) & ~2047u) + ((le32(BOOT + 16) + 2047) & ~2047u);
#else
    uint32_t tree = 2048 + le32(BOOT + 2048 + 44);
#endif
    BOOT[tree + 4999] ^= 1;
    stage();
    CHECK(CALL(TRY, 0, 2) == USER_EINVAL && !writes && !le32(RECORD));
    BOOT[tree + 4999] ^= 1;
    stage();
    CHECK(!CALL(TRY, 0, 2) && !writes);
    CHECK(!memcmp(RECORD, "SOS2TRY1", 8));
    CHECK(CALL(BEGIN, UPDATE, USER_UPDATE_HEADER) == USER_EBUSY);

    /* A torn request, failed flush, and damaged candidate each fall
     * through to the old system. Only the intact request can transfer. */
    uint8_t saved[512];
    memcpy(saved, RECORD, 512);
    RECORD[20] ^= 1;
    system_update_trial_boot(&d);
    memcpy(RECORD, saved, 512);
    fail_sync = true;
    system_update_trial_boot(&d);
    fail_sync = false;
    memcpy(RECORD, saved, 512);
    CACHE[6000] ^= 1;
    system_update_trial_boot(&d);
    CHECK(!memcmp(RECORD, (uint8_t[512]){0}, 512) && !writes);
    CACHE[6000] ^= 1;
    system_update_trial_boot(&d);
    CHECK(!writes && !le32((void *)(uintptr_t)RD));
    memcpy(RECORD, saved, 512);
    system_update_trial_boot(&d);
    panic("did not enter the trial kernel");
#endif
}
