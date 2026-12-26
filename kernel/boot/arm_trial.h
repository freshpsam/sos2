#ifndef SOS2_ARM_TRIAL_H
#define SOS2_ARM_TRIAL_H

#if defined(SOS2_PHONE) || defined(SOS2_BOARD_GTA7LITE)
#define ARM_TRIALS 1
/* Versioned entry in both raw ARM Images, just past the boot header.
 * At +64: magic and physical end of the kernel allocation, then the code
 * that copies the Image to its link address. See each ARM boot.S. */
#define ARM_TRIAL_MAGIC 0x31545241
#define ARM_TRIAL_ENTRY 72

#define TRIAL_MINUTES_MAX 1440

#ifndef __ASSEMBLER__
#include "devices.h"
#include "user_abi.h"

/* Passed in RAM only, between kernels with the same ARM_TRIAL_MAGIC. */
struct arm_trial {
    struct user_update_header header;
    uint32_t minutes, ramdisk_size;
    char bootargs[256];
};

/* An Android boot image's header is one such page, and each part begins one. */
enum { ANDROID_PAGE = 2048 };

/* Before display, SMP and the normal driver startup, on a validated handoff. */
void system_update_trial_boot(struct platform_devices *);
void system_update_trial_panic(void);
const struct arm_trial *arm_trial_current(void);
bool arm_trial_compatible(uint32_t size);
void arm_trial_load(const struct platform_devices *, struct arm_trial *);
#endif
#endif
#endif
