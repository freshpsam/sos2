#include "process/kernel_io.h"
#include "platform.h"
#include "storage/storage.h"
#include "virtio.h"

/* QEMU's disk image as virtio's block device: IN, OUT and FLUSH, one request
 * at a time. The service worker yields to the desktop while it waits. Host
 * scheduling and durable flushes can exceed 100 ms: bounded seconds. */
enum { IN = 0, OUT = 1, FLUSH = 4, READ_ONLY = 1 << 5, CAN_FLUSH = 1 << 9, SECTORS = 8 };

static struct virtio_queue queue;
static struct {
    uint32_t type, reserved;
    uint64_t sector;
} request __attribute__((aligned(16)));
static unsigned char buffer[SECTORS * 512] __attribute__((aligned(4096)));
static volatile unsigned char status;
static uintptr_t device;

static bool adopt(const struct platform_devices *d, uint64_t *sectors) {
    uint32_t offered;
    if (virtio_find(d, VIRTIO_BLOCK, 1) || !(device = virtio_find(d, VIRTIO_BLOCK, 0)))
        return false;
    if (virtio_start(device, CAN_FLUSH, &offered) &&
        (offered & (CAN_FLUSH | READ_ONLY)) == CAN_FLUSH &&
        virtio_queue_init(&queue, device, 0, 8) &&
        virtio_config(device, 0, sectors, sizeof(*sectors)) && virtio_run(device))
        return true;
    virtio_stop(&device);
    return false;
}

static bool serving(void) { return device != 0; }

static bool submit(uint32_t type, uint64_t sector, unsigned bytes) {
    if (!device) return false;
    request.type = type;
    request.sector = sector;
    status = 0xff;
    struct virtio_part parts[3] = {{&request, sizeof(request), false}, {buffer, bytes, type == IN}};
    unsigned count = bytes ? 2 : 1;
    parts[count++] = (struct virtio_part){&status, 1, true};
    virtio_ask(&queue, parts, count);
    int done;
    while (!(done = virtio_answered(&queue, type == IN ? bytes + 1 : 1,
                                    type == FLUSH ? 10000000 : 5000000)))
        kernel_io_wait();
    if (done < 0) virtio_stop(&device);
    return done > 0 && !status;
}

static bool transfer(bool writing, uint64_t sector, void *data, unsigned count) {
    if (writing) memcpy(buffer, data, count * 512);
    if (!submit(writing ? OUT : IN, sector, count * 512)) return false;
    if (!writing) memcpy(data, buffer, count * 512);
    return true;
}

static bool flush(void) { return submit(FLUSH, 0, 0); }

const struct disk_driver disk_driver = {.layout = DISK_RAW,
                                        .adopt = adopt,
                                        .serving = serving,
                                        .transfer = transfer,
                                        .flush = flush,
                                        .at_once = SECTORS};
