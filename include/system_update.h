#ifndef SOS2_SYSTEM_UPDATE_H
#define SOS2_SYSTEM_UPDATE_H
#include "fdt.h"
#include "vm.h"

/* SYS_UPDATE (include/user_abi.h) installs apps on mounted SOS2 userdata.
 * An installed system with boot and cache regions also stages, verifies
 * and installs system updates. Restart works everywhere. */
/* An installed system opens its storage regions before mounting userdata. */
void system_update_init(const struct platform_devices *);
/* USER_UPDATE_INFO and USER_UPDATE_APPS, answered on the syscall path without
 * I/O. */
int32_t system_update_info(struct vm_space *, user_ptr address);
int32_t system_update_apps(struct vm_space *, user_ptr address, uint32_t size);
/* The other operations, on the service worker while the calling thread waits. */
int32_t system_update_call(uint32_t pid, struct vm_space *, uint32_t op, user_ptr address,
                           uint32_t size);
/* A process ended: an update it was still receiving is abandoned, one
 * already writing the boot image finished. */
void system_update_release(uint32_t pid);
/* For the USB fastboot links (boards/gta7lite/fastboot.c,
 * boards/nexus5/fastboot.c), on CPU 0: whether a boot image is being
 * written, during which nothing restarts or reads it; a restart,
 * into the tablet's download mode if asked, which returns only when it did
 * not happen; and the running system's release name ("" without one). */
bool system_update_busy(void);
int32_t system_update_restart(bool download_mode);
const char *system_update_running_release(void);
#ifdef SOS2_BOARD_GTA7LITE
/* fastboot's download and flash of the installed boot image, in place of a
 * downloaded update. Begin reserves the update state for an image of `size` bytes;
 * receive streams it to cache; install checks it is the
 * tablet's installed image (tools/package_gta7lite.py) and writes it as an
 * update is written, the first sector last, reporting progress as it goes.
 * Each returns NULL or why it failed; the eMMC must be free of the service
 * worker's jobs while install runs. */
/* The largest image begin takes and the boot partition's size: 0 when this
 * is not the installed system. */
uint32_t system_update_boot_capacity(void);
uint32_t system_update_boot_partition(void);
const char *system_update_boot_begin(uint32_t size);
const char *system_update_boot_receive(bool (*read)(void *data, uint32_t size));
const char *system_update_boot_install(void (*progress)(uint32_t done, uint32_t total,
                                                        bool checking));
/* A download no flash will write (another command came, or its reply or
 * the eMMC failed): discard the staged download unless the install is writing. */
void system_update_boot_abandon(void);
#endif

#endif
